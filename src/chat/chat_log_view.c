/* Производные строки и задания: вход только из проверенного журнала, без транспорта/подписания. */
#include "chat_log_priv.h"
#include "../group/admin_state.h"
#include "../attachments/observe.h"
#include "../db_schema.h"
#include <limits.h>

int cl_message_syntax(sqlite3* db, const struct db_sync_record* r) {
    if (memchr(r->data, 0, r->size)) return 0;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT CASE WHEN NOT json_valid(?1) THEN 0 ELSE json_type(?1)='object'"
        " AND json_type(?1,'$.ct')='text' AND json_type(?1,'$.d')='text'"
        " AND (json_type(?1,'$.reply_quote') IS NULL OR (json_type(?1,'$.reply_quote')='text'"
        " AND length(json_extract(?1,'$.reply_quote'))>0 AND instr(json_extract(?1,'$.reply_quote'),char(0))=0"
        " AND json_type(?1,'$.reply_to')='text' AND length(CAST(json_extract(?1,'$.reply_to') AS BLOB))=64"
        " AND json_extract(?1,'$.reply_to') NOT GLOB '*[^0-9a-f]*' AND json_extract(?1,'$.reply_to')!=printf('%064d',0)))"
        " AND (NOT ?2 OR (json_extract(?1,'$.deleted')=1 AND json_extract(?1,'$.ct')='text/plain'"
        " AND json_extract(?1,'$.d')='')) END", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, r->data, (int)r->size, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(st, 2, r->action == CL_DELETE);
    if (!rc) rc = sqlite3_step(st);
    int valid = rc == SQLITE_ROW && sqlite3_column_int(st, 0), final = sqlite3_finalize(st);
    return rc == SQLITE_ROW && !final ? valid : cl_error(db, "action JSON syntax", rc == SQLITE_ROW ? final : rc);
}

/* Проверяем применимость к уже выбранной версии после проверки синтаксиса. */
static int message_applicable(sqlite3* db, const struct db_sync_record* r, const char* previous, int deleted) {
    if (r->action == CL_CREATE) return previous == NULL;
    if (!previous || deleted) return 0;
    sqlite3_stmt* st = NULL;
    const char* query = r->action == CL_EDIT
        ? "SELECT json_extract(?2,'$.ct') IN('text','text/plain') AND json_remove(?1,'$.d')=json_remove(?2,'$.d')"
        : "SELECT json_remove(?1,'$.ct','$.d','$.deleted')=json_remove(?2,'$.ct','$.d','$.deleted')";
    int rc = sqlite3_prepare_v2(db, query, -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, r->data, (int)r->size, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 2, previous, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    int valid = rc == SQLITE_ROW && sqlite3_column_int(st, 0), final = sqlite3_finalize(st);
    return rc == SQLITE_ROW && !final ? valid : cl_error(db, "action permissions", rc == SQLITE_ROW ? final : rc);
}

/* Проекция может пропускать блок без остановки проверенной цепочки. */
static void log_skipped_action(const struct member_log_record* block, const char* reason) {
    DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "CHAT projection skipped ch=%s author=%s seq=%llu action=%u reason=%s",
        block->channel, sc_public_key_hex(block->member, (char[65]){0}), (unsigned long long)block->seq, block->body[0], reason);
}

/* Эти столбцы уже проверены при приёме. Повторный расчёт не декодирует сетевые пакеты. */
static int load_stored_action(sqlite3_stmt* st, const char* channel, const uint8_t scope[32], struct member_log_record* block) {
    const void* member = sqlite3_column_blob(st, 0);
    const void* grant = sqlite3_column_blob(st, 3);
    const void* signature = sqlite3_column_blob(st, 4);
    const void* hash = sqlite3_column_blob(st, 6);
    block->body = sqlite3_column_blob(st, 5);
    block->body_size = sqlite3_column_bytes(st, 5);
    if (!member || !grant || !signature || !block->body || !hash || !block->body_size ||
        sqlite3_column_bytes(st, 0) != 32 || sqlite3_column_bytes(st, 3) != 32 ||
        sqlite3_column_bytes(st, 4) != 64 || sqlite3_column_bytes(st, 6) != 32) return SQLITE_CORRUPT;
    block->seq = (uint64_t)sqlite3_column_int64(st, 1);
    block->time_us = (uint64_t)sqlite3_column_int64(st, 2);
    memcpy(block->member, member, 32);
    memcpy(block->grant, grant, 32);
    memcpy(block->signature, signature, 64);
    memcpy(block->scope, scope, 32);
    memcpy(block->hash, hash, 32);
    strcpy(block->channel, channel);
    return SQLITE_OK;
}

static int project_feedback(sqlite3* db, const struct member_log_record* block) {
    int allowed = cl_authorized(db, block);
    if (allowed <= 0) return allowed;
    struct chat_feedback_record feedback;
    if (cl_decode_feedback(block, &feedback)) return cl_error(db, "stored feedback body", SQLITE_CORRUPT);
    int rc = chat_feedback_project_write(db, block->channel, &feedback);
    return rc < 0 ? rc : 0;
}

static int replay_feedback(sqlite3* db, const char* channel, const uint8_t scope[32]) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT member_id,seq,time_us,grant_id,signature,body,block_hash FROM member_log"
        " WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND scope_id=?2 AND substr(body,1,1)=x'02'"
        " ORDER BY member_id,seq", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
    if (!rc) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        struct member_log_record block;
        int code = load_stored_action(st, channel, scope, &block);
        if (!code) code = -project_feedback(db, &block);
        if (code) { rc = code; break; }
    }
    return cl_finish(db, st, rc, "replay feedback");
}

static int moderate(sqlite3* db, const char* channel, struct db_sync_record* winner, char* data, uint8_t revision[32], int* deleted) {
    if (*deleted) return 0;
    uint8_t identity[96];
    char* text = NULL;
    int action = 0;
    int rc = admin_state_moderation(db, channel, winner->author_ed, winner->message_id, &action, identity + 32, &text);
    if (rc || !action) return rc ? -rc : 0;
    sqlite3_stmt* st = NULL;
    const char* sql = action == ADMIN_LOG_MESSAGE_DELETE
        ? "SELECT json_set(json_remove(?1,'$.d'),'$.ct','text/plain','$.d','','$.deleted',json('true'))"
        : "SELECT json_set(?1,'$.d',?2) WHERE json_extract(?1,'$.ct') IN('text/plain','text')";
    rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, data, (int)winner->size, SQLITE_STATIC);
    if (!rc && text) rc = sqlite3_bind_text(st, 2, text, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char* json = (const char*)sqlite3_column_text(st, 0);
        int bytes = sqlite3_column_bytes(st, 0);
        if (!json) rc = SQLITE_NOMEM;
        else if (bytes > DB_SYNC_MESSAGE_MAX) {
            DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "CHAT moderation too long ch=%s bytes=%d", channel, bytes);
            rc = SQLITE_DONE;
        } else {
            memcpy(identity, revision, 32);
            if (EVP_Digest(identity, sizeof(identity), revision, NULL, EVP_sha256(), NULL) != 1) rc = SQLITE_ERROR;
            else {
                memcpy(data, json, (size_t)bytes + 1);
                winner->size = (size_t)bytes;
                *deleted = action == ADMIN_LOG_MESSAGE_DELETE;
                rc = SQLITE_DONE;
            }
        }
    }
    int code = cl_finish(db, st, rc, "moderate message projection");
    sqlite3_free(text);
    return code;
}

static int project_scope(sqlite3* db, const char* channel, const uint8_t scope[32], int initial, int feedback) {
    if (!chat_channel_valid(channel) || sqlite3_get_autocommit(db)) return cl_error(db, "projection WRITE required", SQLITE_MISUSE);
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT revision,author_seq,hidden FROM chat_messages"
        " WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND message_id=?2", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    uint8_t old_revision[32];
    uint64_t old_seq = 0;
    int existed = rc == SQLITE_ROW, was_hidden = 0;
    if (existed) {
        const void* stored = sqlite3_column_blob(st, 0);
        if (!stored || sqlite3_column_bytes(st, 0) != 32) rc = SQLITE_CORRUPT;
        else {
            memcpy(old_revision, stored, 32);
            old_seq = (uint64_t)sqlite3_column_int64(st, 1);
            was_hidden = sqlite3_column_int(st, 2);
        }
    }
    int final = sqlite3_finalize(st);
    st = NULL;
    int code = (rc == SQLITE_ROW || rc == SQLITE_DONE) && !final ? 0 : cl_error(db, "old projection", rc == SQLITE_ROW ? final : rc);
    if (code) goto done;
    rc = sqlite3_prepare_v2(db, "SELECT member_id,seq,time_us,grant_id,signature,body,block_hash FROM member_log"
        " WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND scope_id=?2"
        " AND substr(body,1,1) IN(x'01',x'03',x'04') ORDER BY member_id,seq", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
    struct db_sync_record winner = {0};
    char winner_data[DB_SYNC_MESSAGE_MAX + 1];
    uint8_t revision[32];
    int created = 0, deleted = 0;
    if (!rc)
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            struct member_log_record b;
            int read = load_stored_action(st, channel, scope, &b);
            if (read) { rc = read; break; }
            uint64_t seq = b.seq, local_id;
            const uint8_t* member = b.member;
            int allowed = cl_authorized(db, &b);
            if (allowed < 0) { rc = -allowed; break; }
            if (!allowed) continue;
            {
                struct db_sync_record r;
                if (cl_decode_message(&b, &r)) {
                    log_skipped_action(&b, "message fields");
                    continue;
                }
                int valid = cl_message_syntax(db, &r);
                if (valid > 0) valid = message_applicable(db, &r, created ? winner_data : NULL, deleted);
                if (valid < 0) {
                    rc = -valid;
                    break;
                }
                if (!valid) {
                    log_skipped_action(&b, "message syntax or current state");
                    continue;
                }
                int lookup = topo_node_sqlite_member_local_id(db, channel, member, 0, &local_id, &rc);
                if (lookup) { if (!rc) rc = SQLITE_AUTH; break; }
                rc = SQLITE_ROW;
                r.author = local_id;
                if (r.action == CL_CREATE) {
                    enum attachment_observe_skip skip;
                    int observed = attachment_manifest_observe_write(db, ATTACHMENT_OWNER_CHAT, channel, scope,
                        r.author_ed, r.data, r.size, &skip);
                    if (observed) { rc = observed; break; }
                    if (skip == ATTACHMENT_OBSERVE_INVALID) { log_skipped_action(&b, "attachment manifest"); continue; }
                    if (skip == ATTACHMENT_OBSERVE_CONFLICT)
                        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "CHAT attachment skipped ch=%s author=%s seq=%llu action=%u reason=conflicting UUID",
                            channel, sc_public_key_hex(member, (char[65]){0}), (unsigned long long)seq, b.body[0]);
                }
                winner = r;
                memcpy(revision, b.hash, sizeof(revision));
                memcpy(winner_data, r.data, r.size);
                winner_data[r.size] = 0;
                winner.data = winner_data;
                created = 1;
                deleted = r.action == CL_DELETE;
            }
        }
    code = cl_finish(db, st, rc, "replay object");
    st = NULL;
    if (code) goto done;
    if (created) {
        code = moderate(db, channel, &winner, winner_data, revision, &deleted);
        if (code) goto done;
    }
    rc = sqlite3_prepare_v2(db, "UPDATE attachment_refs SET released=?3 WHERE owner=1 AND namespace=?1 AND message=?2", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(st, 3, !created || deleted);
    if (!rc) rc = sqlite3_step(st);
    code = cl_finish(db, st, rc, "attachment reference visibility");
    st = NULL;
    if (code) goto done;
    if (created && (!existed || memcmp(old_revision, revision, sizeof(revision)))) {
        rc = sqlite3_prepare_v2(db, "INSERT INTO chat_messages VALUES("
            "(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1),?2,?3,?4,?5,?6,?7,?8,?9)"
            " ON CONFLICT(group_id,message_id) DO UPDATE SET author_ed=excluded.author_ed,created_at=excluded.created_at,"
            " edited_at=excluded.edited_at,author_seq=excluded.author_seq,revision=excluded.revision,data=excluded.data,hidden=excluded.hidden",
            -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 3, winner.author_ed, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int64(st, 4, (sqlite3_int64)winner.timestamp);
        if (!rc) rc = sqlite3_bind_int64(st, 5, (sqlite3_int64)winner.revision.edited_at);
        if (!rc) rc = sqlite3_bind_int64(st, 6, (sqlite3_int64)winner.revision.ver);
        if (!rc) rc = sqlite3_bind_blob(st, 7, revision, sizeof(revision), SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_text(st, 8, winner_data, (int)winner.size, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int(st, 9, deleted);
        if (!rc) rc = sqlite3_step(st);
        code = cl_finish(db, st, rc, "store message projection");
        st = NULL;
        if (code) goto done;
        rc = sqlite3_prepare_v2(db, "INSERT INTO chat_message_local(group_id,message_id)"
            " VALUES((SELECT ed25519_pubkey FROM channels WHERE channel_id=?1),?2)"
            " ON CONFLICT(group_id,message_id) DO UPDATE SET flags=0,delivered_peers=0,delivery_chain='' WHERE ?3", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int(st, 3, old_seq != winner.revision.ver);
        if (!rc) rc = sqlite3_step(st);
        code = cl_finish(db, st, rc, "message local metadata");
        st = NULL;
        if (code) goto done;
        rc = sqlite3_prepare_v2(
            db,
            "INSERT INTO chat_effects(group_id,message_id,version,initial,updated) VALUES((SELECT ed25519_pubkey FROM channels WHERE channel_id=?1),?2,?3,?4,?5)"
            " ON CONFLICT(group_id,message_id) DO UPDATE SET version=excluded.version,initial=excluded.initial,updated=excluded.updated,notified=0",
            -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)winner.revision.ver);
        if (!rc) rc = sqlite3_bind_int(st, 4, initial);
        if (!rc) rc = sqlite3_bind_int(st, 5, existed);
        if (!rc) rc = sqlite3_step(st);
        code = cl_finish(db, st, rc, "schedule content effects");
        st = NULL;
    }
    if (!created && existed) {
        rc = sqlite3_prepare_v2(db, "DELETE FROM chat_messages WHERE group_id="
            "(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND message_id=?2", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        code = cl_finish(db, st, rc, "remove inadmissible message");
        st = NULL;
        if (code) goto done;
        rc = sqlite3_prepare_v2(db, "DELETE FROM chat_effects WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?) AND message_id=?", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, scope, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        code = cl_finish(db, st, rc, "cancel obsolete content effects");
        st = NULL;
    }
    feedback |= created && !deleted && (!existed || was_hidden);
    if (!code && (feedback || !created || deleted)) code = chat_feedback_clear_scope(db, channel, scope);
    if (!code && feedback && created && !deleted) code = replay_feedback(db, channel, scope);
done:
    if (st) sqlite3_finalize(st);
    return code;
}
int cl_project_scope(sqlite3* db, const char* channel, const uint8_t scope[32], int initial) {
    return project_scope(db, channel, scope, initial, 1);
}

int cl_project_block(sqlite3* db, const struct member_log_record* block, int initial) {
    switch (block->body[0]) {
    case MEMBER_LOG_INVITATION: return 0;
    case CL_FEEDBACK: return project_feedback(db, block);
    default: return project_scope(db, block->channel, block->scope, initial, block->body[0] == CL_CREATE);
    }
}

/* При отзыве голоса или реакции ищем предыдущий допустимый блок только этого автора. */
static int restore_feedback(sqlite3* db, const char* channel, const uint8_t id[32], const uint8_t author[32], uint8_t kind) {
    sqlite3_stmt* st = NULL;
    uint8_t opcode[] = {CL_FEEDBACK,kind};
    int rc = sqlite3_prepare_v2(db, "SELECT b.member_id,b.seq,b.time_us,b.grant_id,b.signature,b.body,b.block_hash FROM member_log b"
        " JOIN chat_messages m ON m.group_id=b.group_id AND m.message_id=b.scope_id AND m.hidden=0"
        " WHERE b.group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND b.scope_id=?2"
        " AND member_id=?3 AND substr(body,1,2)=?4 ORDER BY seq DESC", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, id, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, author, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 4, opcode, sizeof(opcode), SQLITE_STATIC);
    int restored = 0;
    if (!rc) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        struct member_log_record block;
        int code = load_stored_action(st, channel, id, &block);
        if (code) { rc = code; break; }
        int allowed = cl_authorized(db, &block);
        if (allowed < 0) { rc = -allowed; break; }
        if (!allowed) continue;
        struct chat_feedback_record record;
        if (cl_decode_feedback(&block, &record)) { rc = SQLITE_CORRUPT; break; }
        restored = chat_feedback_restore_write(db, channel, &record);
        if (restored < 0) { rc = -restored; break; }
        if (restored) { rc = SQLITE_DONE; break; }
    }
    int code = cl_finish(db, st, rc, "find prior feedback");
    if (code || restored) return code;
    struct chat_feedback_record removed = {.kind=kind};
    memcpy(removed.message_id, id, 32);
    memcpy(removed.author_ed, author, 32);
    code = chat_feedback_restore_write(db, channel, &removed);
    return code < 0 ? code : 0;
}

int chat_log_apply_admin(sqlite3* db, const char* channel, int* changed) {
    if (changed) *changed = 0;
    for (;;) {
        uint8_t id[32], author[32];
        int kind = 0;
        sqlite3_stmt* st = NULL;
        int rc = sqlite3_prepare_v2(db, "SELECT message_id,author_ed,kind FROM chat_dirty_messages WHERE group_id="
            "(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) ORDER BY message_id,author_ed,kind LIMIT 1", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        int found = rc == SQLITE_ROW;
        if (found) {
            const void* value = sqlite3_column_blob(st, 0);
            if (!value || sqlite3_column_bytes(st, 0) != 32) rc = SQLITE_CORRUPT;
            else {
                memcpy(id, value, 32);
                kind = sqlite3_column_int(st, 2);
                const void* owner = sqlite3_column_blob(st, 1);
                if (kind && (!owner || sqlite3_column_bytes(st, 1) != 32)) rc = SQLITE_CORRUPT;
                else {
                    if (kind) memcpy(author, owner, 32);
                    rc = SQLITE_DONE;
                }
            }
        }
        int code = cl_finish(db, st, rc, "dirty message lookup");
        if (code || !found) return code;
        code = kind ? restore_feedback(db, channel, id, author, kind) : project_scope(db, channel, id, 1, 0);
        if (code) return code;
        const char* query = kind
            ? "DELETE FROM chat_dirty_messages WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1)"
              " AND message_id=?2 AND author_ed=?3 AND kind=?4"
            : "DELETE FROM chat_dirty_messages WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1)"
              " AND message_id=?2 AND author_ed=x'' AND kind=0";
        rc = sqlite3_prepare_v2(db, query, -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, id, 32, SQLITE_STATIC);
        if (!rc && kind) rc = sqlite3_bind_blob(st, 3, author, 32, SQLITE_STATIC);
        if (!rc && kind) rc = sqlite3_bind_int(st, 4, kind);
        if (!rc) rc = sqlite3_step(st);
        if (rc == SQLITE_DONE && sqlite3_changes(db) != 1) rc = SQLITE_CORRUPT;
        code = cl_finish(db, st, rc, "clear dirty message");
        if (code) return code;
        if (changed) *changed = 1;
    }
}

int cl_cache_ready(sqlite3* db, const char* channel) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO chat_cache_ready SELECT ed25519_pubkey FROM channels WHERE channel_id=?1",
        -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    return cl_finish(db, st, rc, "mark CHAT cache ready");
}

static int rebuild(sqlite3* db, const char* channel, int* changed) {
    if (changed) *changed = 0;
    sqlite3_stmt* st = NULL;
    int rc;
    uint8_t last[32], ids[128][32];
    int code = 0, seen = 0;
    size_t count;
    do {
        count = 0;
        rc = sqlite3_prepare_v2(db, seen
            ? "SELECT DISTINCT scope_id FROM member_log WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1)"
              " AND scope_id>?2 AND substr(body,1,1) IN(x'01',x'03',x'04') ORDER BY scope_id LIMIT 128"
            : "SELECT DISTINCT scope_id FROM member_log WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1)"
              " AND substr(body,1,1) IN(x'01',x'03',x'04') ORDER BY scope_id LIMIT 128", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
        if (!rc && seen) rc = sqlite3_bind_blob(st, 2, last, 32, SQLITE_STATIC);
        if (!rc) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const void* id = sqlite3_column_blob(st, 0);
            if (!id || count == sizeof(ids) / sizeof(ids[0]) || sqlite3_column_bytes(st, 0) != 32) { rc = SQLITE_CORRUPT; break; }
            memcpy(ids[count++], id, 32);
        }
        code = cl_finish(db, st, rc, "projection scope page");
        for (size_t i = 0; !code && i < count; i++) code = cl_project_scope(db, channel, ids[i], 1);
        if (count) {
            seen = 1;
            memcpy(last, ids[count - 1], 32);
        }
    } while (!code && count == sizeof(ids) / sizeof(ids[0]));
    if (!code) code = cl_cache_ready(db, channel);
    if (!code && changed) *changed = seen;
    return code;
}
int chat_log_rebuild(sqlite3* db, const char* channel) {
    return rebuild(db, channel, NULL);
}

int chat_log_resume_after_join(sqlite3* db, const char* channel, int* changed) {
    if (changed) *changed = 0;
    if (!db || !chat_channel_valid(channel) || sqlite3_get_autocommit(db))
        return cl_error(db, "resume cache requires channel and WRITE", SQLITE_MISUSE);
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT EXISTS(SELECT 1 FROM chat_cache_ready r WHERE r.group_id=c.ed25519_pubkey)"
        " FROM channels c WHERE c.channel_id=?1 AND c.group_type='chat'", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    int is_chat = rc == SQLITE_ROW;
    int ready = is_chat && sqlite3_column_int(st, 0);
    int code = cl_finish(db, st, is_chat ? SQLITE_DONE : rc, "read cache readiness after JOIN");
    if (code || !is_chat) return code;
    int rebuilt = 0, updated = 0;
    if (!ready) {
        code = rebuild(db, channel, &rebuilt);
        if (!code && rebuilt) DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "CHAT cache restored on JOIN ch=%s", channel);
    }
    if (!code) code = chat_log_apply_admin(db, channel, &updated);
    if (!code && changed) *changed = rebuilt || updated;
    return code;
}
int chat_log_effect_current(sqlite3* db, const char* channel, const uint8_t message[32], uint64_t version) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT 1 FROM chat_messages WHERE group_id="
        "(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND message_id=?2 AND author_seq=?3", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, message, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)version);
    if (!rc) rc = sqlite3_step(st);
    int found = rc == SQLITE_ROW, final = sqlite3_finalize(st);
    return (rc == SQLITE_ROW || rc == SQLITE_DONE) && !final ? found : cl_error(db, "effect generation", rc);
}
int chat_log_effect_complete(sqlite3* db, const char* channel, const uint8_t message[32], uint64_t version) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "DELETE FROM chat_effects WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?) AND message_id=? AND version=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, message, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)version);
    if (!rc) rc = sqlite3_step(st);
    return -cl_finish(db, st, rc, "complete content effect");
}
