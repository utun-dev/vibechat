#include "chat_feedback.h"
#include "chat_log.h"
#include "../ntp_time.h"
#include "../db_schema.h"
#include "db_sync.h"
#include "chat_poll.h"
#include "merkle_sync.h"
#include "member_sync.h"
#include "group_policy.h"
#include "chat_event.h"
#include "chat_core_priv.h"
#include "../utun_instance.h"
#include "../routing_layer/topo_node_sqlite.h"
#include "../transport_layer/secure_channel.h"
#include "../../lib/platform_compat.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "../../lib/db_async.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

static void fb_write64(uint8_t* p, uint64_t n) {
    n = htobe64(n);
    memcpy(p, &n, 8);
}
/* Общая диагностика ошибок SQLite. */
static int fb_sql_error(sqlite3* db, const char* channel, const char* op, int rc) {
    DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback: %s ch=%s rc=%d: %s", op, channel, rc,
                db && (sqlite3_errcode(db) & 255) == (rc & 255) ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    return -rc;
}
/* Старые runtime-вызовы используют текущую ошибку соединения; SQL-часть всегда передаёт точный rc. */
static int fb_db_error(struct UTUN_INSTANCE* inst, const char* channel, const char* op) {
    sqlite3* db = inst ? inst->topo_sqlite_db : NULL;
    int rc = db ? sqlite3_errcode(db) : SQLITE_MISUSE;
    return fb_sql_error(db, channel, op, rc == SQLITE_OK ? SQLITE_ERROR : rc);
}

/* Канонический ID сообщения не зависит от локального порядкового номера. */
int db_sync_message_id(uint64_t timestamp, const uint8_t author[32], const struct db_message_revision* revision, uint8_t id[32]) {
    static const char domain[] = "utun-chat-message-v5";
    uint8_t body[sizeof(domain) - 1 + 8 + 32 + 16 + 32];
    if (!author || !revision || !id) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback: invalid message identity arguments");
        return -1;
    }
    memcpy(body, domain, sizeof(domain) - 1);
    fb_write64(body + sizeof(domain) - 1, timestamp);
    memcpy(body + sizeof(domain) - 1 + 8, author, 32);
    memcpy(body + sizeof(domain) - 1 + 40, revision->nonce, 16);
    memcpy(body + sizeof(domain) - 1 + 56, revision->generation, 32);
    if (EVP_Digest(body, sizeof(body), id, NULL, EVP_sha256(), NULL) != 1) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback: message identity digest failed");
        return -1;
    }
    return 0;
}

static int feedback_bind(sqlite3_stmt* st, const char* channel, const uint8_t message[32]) {
    int rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, message, 32, SQLITE_STATIC);
    return rc;
}

int chat_feedback_get(sqlite3* db, const char* channel, const uint8_t message_id[32], const uint8_t author_ed[32], uint8_t kind,
                      struct chat_feedback_record* out) {
    if (!db || !chat_channel_valid(channel) || !message_id || !author_ed || !out ||
        (kind != CHAT_FEEDBACK_REACTION && kind != CHAT_FEEDBACK_ANSWER))
        return fb_sql_error(db, channel, "lookup arguments", SQLITE_MISUSE);
    const char* sql = kind == CHAT_FEEDBACK_REACTION
        ? "SELECT seq,emoji FROM chat_reactions"
          " WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND message_id=?2 AND author_ed=?3"
        : "SELECT seq,choices,custom FROM chat_poll_answers"
          " WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND message_id=?2 AND author_ed=?3";
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (!rc) rc = feedback_bind(st, channel, message_id);
    if (!rc) rc = sqlite3_bind_blob(st, 3, author_ed, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    struct chat_feedback_record record = {.kind=kind};
    if (rc == SQLITE_ROW) {
        int len;
        record.ver = (uint64_t)sqlite3_column_int64(st, 0);
        if (kind == CHAT_FEEDBACK_REACTION) {
            uint8_t emoji = sqlite3_column_int(st, 1);
            len = chat_reactions_encode(&emoji, sqlite3_column_type(st, 1) != SQLITE_NULL, record.data, sizeof(record.data));
        } else {
            struct chat_poll_answer answer;
            len = chat_poll_answer_from_cache((uint32_t)sqlite3_column_int64(st, 1), (const char*)sqlite3_column_text(st, 2), &answer)
                ? -1 : chat_answer_encode(&answer, record.data, sizeof(record.data));
        }
        if (len < 0 || !record.ver) rc = SQLITE_CORRUPT;
        else record.data_len = len;
    }
    int final = sqlite3_finalize(st);
    if ((rc != SQLITE_ROW && rc != SQLITE_DONE) || final)
        return fb_sql_error(db, channel, "lookup", rc == SQLITE_ROW || rc == SQLITE_DONE ? final : rc);
    if (rc == SQLITE_DONE) return 0;
    memcpy(record.message_id, message_id, 32);
    memcpy(record.author_ed, author_ed, 32);
    *out = record;
    return 1;
}

static void answer_counts(const struct chat_poll_answer* answer, int delta, int counts[CHAT_POLL_OPTIONS_MAX + 2]) {
    for (unsigned i = 0; i < answer->count; i++) counts[answer->choices[i]] += delta;
    if (answer->count || answer->custom[0]) counts[CHAT_POLL_OPTIONS_MAX] += delta;
    if (answer->custom[0]) counts[CHAT_POLL_OPTIONS_MAX + 1] += delta;
}

static int update_totals(sqlite3* db, const char* channel, const struct chat_feedback_record* r, const int* counts, unsigned count) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "INSERT INTO chat_totals VALUES((SELECT ed25519_pubkey FROM channels WHERE channel_id=?1),"
        "?2,?3,?4,max(?5,0)) ON CONFLICT(group_id,message_id,kind,option) DO UPDATE SET count=count+?5", -1, &st, NULL);
    if (!rc) rc = feedback_bind(st, channel, r->message_id);
    for (unsigned i = 0; !rc && i < count; i++) {
        if (!counts[i]) continue;
        int kind = r->kind;
        unsigned option = i;
        if (kind == CHAT_FEEDBACK_ANSWER && i >= CHAT_POLL_OPTIONS_MAX) {
            kind = CHAT_TOTAL_VOTERS + i - CHAT_POLL_OPTIONS_MAX;
            option = 0;
        }
        rc = sqlite3_bind_int(st, 3, kind);
        if (!rc) rc = sqlite3_bind_int(st, 4, option);
        if (!rc) rc = sqlite3_bind_int(st, 5, counts[i]);
        if (!rc) rc = sqlite3_step(st);
        if (rc == SQLITE_DONE) rc = sqlite3_reset(st);
    }
    int final = sqlite3_finalize(st);
    if (rc || final) return fb_sql_error(db, channel, "update totals", rc ? rc : final);
    rc = sqlite3_prepare_v2(db, "DELETE FROM chat_totals WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1)"
        " AND message_id=?2 AND count=0", -1, &st, NULL);
    if (!rc) rc = feedback_bind(st, channel, r->message_id);
    if (!rc) rc = sqlite3_step(st);
    final = sqlite3_finalize(st);
    return rc != SQLITE_DONE || final ? fb_sql_error(db, channel, "clear zero totals", rc == SQLITE_DONE ? final : rc) : 0;
}

/* Сюда попадает только проверенный блок личного журнала в транзакции вызывающего. */
static int project_write(sqlite3* db, const char* channel, const struct chat_feedback_record* r, int restoring) {
    if (!db || !r || !chat_channel_valid(channel) || sqlite3_get_autocommit(db) ||
        chat_feedback_validate_data(r->kind, r->data, r->data_len))
        return fb_sql_error(db, channel, "projection arguments", SQLITE_MISUSE);
    struct chat_poll poll;
    int is_poll, target = chat_poll_target(db, channel, r->message_id, &poll, &is_poll);
    if (target) return target < 0 ? target : 0;
    struct chat_feedback_record old;
    int found = chat_feedback_get(db, channel, r->message_id, r->author_ed, r->kind, &old);
    if (found < 0) return found;
    if (!restoring && found && old.ver >= r->ver) return 0;
    if (restoring && found && old.ver == r->ver && old.data_len == r->data_len && !memcmp(old.data, r->data, r->data_len)) return 1;
    if (!r->ver && !found) return 1;

    int counts[CHAT_POLL_OPTIONS_MAX + 2] = {0};
    int emoji = -1;
    struct chat_poll_answer answer = {0};
    uint32_t choices = 0;
    const char* sql;
    if (r->kind == CHAT_FEEDBACK_REACTION) {
        uint8_t selection[CHAT_REACTION_SELECTED_MAX];
        size_t count;
        if (chat_reactions_decode(r->data, r->data_len, selection, &count)) return -SQLITE_MISMATCH;
        if (count) counts[emoji = selection[0]]++;
        if (found) {
            if (chat_reactions_decode(old.data, old.data_len, selection, &count)) return -SQLITE_CORRUPT;
            if (count) counts[selection[0]]--;
        }
        sql = "INSERT INTO chat_reactions VALUES((SELECT ed25519_pubkey FROM channels WHERE channel_id=?1),?2,?3,?5,?4)"
            " ON CONFLICT(group_id,message_id,author_ed) DO UPDATE SET emoji=excluded.emoji,seq=excluded.seq";
    } else {
        if (chat_answer_decode(r->data, r->data_len, &answer)) return -SQLITE_MISMATCH;
        if (!is_poll || !chat_poll_answer_allowed(&poll, &answer)) {
            DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "poll: inapplicable answer ch=%s author=%s seq=%llu",
                channel, sc_public_key_hex(r->author_ed, (char[65]){0}), (unsigned long long)r->ver);
            return 0;
        }
        for (unsigned i = 0; i < answer.count; i++) choices |= UINT32_C(1) << answer.choices[i];
        answer_counts(&answer, 1, counts);
        if (found) {
            struct chat_poll_answer previous;
            if (chat_answer_decode(old.data, old.data_len, &previous)) return -SQLITE_CORRUPT;
            answer_counts(&previous, -1, counts);
        }
        sql = "INSERT INTO chat_poll_answers VALUES((SELECT ed25519_pubkey FROM channels WHERE channel_id=?1),?2,?3,?5,?6,?4)"
            " ON CONFLICT(group_id,message_id,author_ed) DO UPDATE SET choices=excluded.choices,custom=excluded.custom,seq=excluded.seq";
    }
    if (!r->ver) sql = r->kind == CHAT_FEEDBACK_REACTION
        ? "DELETE FROM chat_reactions WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND message_id=?2 AND author_ed=?3"
        : "DELETE FROM chat_poll_answers WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1) AND message_id=?2 AND author_ed=?3";
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (!rc) rc = feedback_bind(st, channel, r->message_id);
    if (!rc) rc = sqlite3_bind_blob(st, 3, r->author_ed, 32, SQLITE_STATIC);
    if (!rc && r->ver) rc = sqlite3_bind_int64(st, 4, (sqlite3_int64)r->ver);
    if (!rc && r->ver && r->kind == CHAT_FEEDBACK_REACTION) rc = emoji < 0 ? sqlite3_bind_null(st, 5) : sqlite3_bind_int(st, 5, emoji);
    if (!rc && r->ver && r->kind == CHAT_FEEDBACK_ANSWER) rc = sqlite3_bind_int64(st, 5, choices);
    if (!rc && r->ver && r->kind == CHAT_FEEDBACK_ANSWER) rc = sqlite3_bind_text(st, 6, answer.custom, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    int final = sqlite3_finalize(st);
    if (rc != SQLITE_DONE || final) return fb_sql_error(db, channel, "write projection", rc == SQLITE_DONE ? final : rc);
    rc = update_totals(db, channel, r, counts, r->kind == CHAT_FEEDBACK_REACTION ? CHAT_REACTION_COUNT : CHAT_POLL_OPTIONS_MAX + 2);
    return rc ? rc : 1;
}

int chat_feedback_project_write(sqlite3* db, const char* channel, const struct chat_feedback_record* r) {
    return project_write(db, channel, r, 0);
}

int chat_feedback_restore_write(sqlite3* db, const char* channel, const struct chat_feedback_record* r) {
    return project_write(db, channel, r, 1);
}

int chat_feedback_clear_scope(sqlite3* db, const char* channel, const uint8_t message_id[32]) {
    static const char* const tables[] = {"chat_reactions", "chat_poll_answers", "chat_totals"};
    for (unsigned i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
        char sql[192];
        snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1)"
            " AND message_id=?2", tables[i]);
        sqlite3_stmt* st = NULL;
        int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
        if (!rc) rc = feedback_bind(st, channel, message_id);
        if (!rc) rc = sqlite3_step(st);
        int final = sqlite3_finalize(st);
        if (rc != SQLITE_DONE || final) return fb_sql_error(db, channel, "clear projection", rc == SQLITE_DONE ? final : rc);
    }
    return 0;
}

/* Событие указывает конкретное сообщение; данные SQLite уже опубликованы. */
void chat_feedback_received(struct UTUN_INSTANCE* inst, const char* channel, const struct chat_feedback_record* r) {
    uint8_t event[98];
    size_t len = strlen(channel);
    event[0] = len;
    memcpy(event + 1, channel, len);
    memcpy(event + 1 + len, r->message_id, 32);
    event[33 + len] = r->kind;
    chat_event_post(inst, CHAT_EVT_FEEDBACK_CHANGED, event, (int)len + 34);
}

/* Завершает только свою транзакцию; неудачный rollback никогда не переходит в commit. */
static int fb_finish_transaction(struct UTUN_INSTANCE* inst, const char* channel, int result) {
    sqlite3* db = inst->topo_sqlite_db;
    if (result >= 0) {
        int rc = sqlite3_exec(db, "COMMIT /* feedback update */", NULL, NULL, NULL);
        if (rc == SQLITE_OK) return result;
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback: commit failed ch=%s rc=%d (%s) db=%s", channel, rc, sqlite3_errstr(rc), sqlite3_errmsg(db));
    }
    if (!sqlite3_get_autocommit(db)) {
        int rc = sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        if (rc != SQLITE_OK)
            DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback: rollback failed ch=%s rc=%d (%s) db=%s", channel, rc, sqlite3_errstr(rc),
                        sqlite3_errmsg(db));
    }
    if (!sqlite3_get_autocommit(db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback: transaction remains open ch=%s; requesting core stop and owner DB close after callback",
                    channel);
        utun_instance_stop(inst);
    }
    return -1;
}

int chat_feedback_set_write(sqlite3* db, const struct member_sync_write_context* context, const char* channel, const uint8_t message_id[32],
                            uint8_t kind, const uint8_t* data, size_t len, struct chat_feedback_record* out, int* changed, int* history_changed) {
    if (history_changed) *history_changed = 0;
    if (!db || !chat_channel_valid(channel) || !context || !context->self || !message_id || !out || !changed || sqlite3_get_autocommit(db) ||
        len > CHAT_FEEDBACK_DATA_MAX || (len && !data) || chat_feedback_validate_data(kind, data, len)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback local WRITE invalid frozen input/caller transaction");
        return SQLITE_MISUSE;
    }
    struct chat_feedback_record record = {.ver = 1, .kind = kind, .data_len = len}, old;
    memcpy(record.message_id, message_id, 32);
    memcpy(record.author_ed, context->public_key, 32);
    if (len) memcpy(record.data, data, len);
    int error = SQLITE_OK;
    uint64_t local_id;
    int status = topo_node_sqlite_member_local_id(db, channel, record.author_ed, 1, &local_id, &error);
    if (status) return status == TOPO_SQLITE_LOOKUP_ERROR ? error : SQLITE_AUTH;
    int found = chat_feedback_get(db, channel, message_id, record.author_ed, kind, &old);
    if (found < 0) return -found;
    if (found && old.data_len == len && !memcmp(old.data, record.data, len)) {
        if (found) record.ver = old.ver;
        *out = record;
        *changed = 0;
        return SQLITE_OK;
    }
    if (found && old.ver >= INT64_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback local version exhausted ch=%s", channel);
        return SQLITE_FULL;
    }
    int journal = chat_log_feedback(db, context, channel, &record, history_changed);
    if (journal) return journal;
    *out = record;
    *changed = 1;
    return SQLITE_OK;
}
void chat_feedback_publish(struct UTUN_INSTANCE* inst, const char* channel, const struct chat_feedback_record* record, int history_changed) {
    chat_log_local_committed(inst, channel, record->ver, history_changed);
    chat_feedback_received(inst, channel, record);
}
int chat_feedback_set(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t message_id[32], uint8_t kind, const uint8_t* data, size_t len,
                      uint64_t* out_ver) {
    if (!inst || db_async_can_write(inst->db_worker) || !sqlite3_get_autocommit(inst->topo_sqlite_db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "synchronous feedback requires synchronous SQL owner");
        return -1;
    }
    sqlite3* db = inst->topo_sqlite_db;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL)) return fb_db_error(inst, channel, "local begin");
    struct member_sync_write_context ctx = {.self = inst->node_id, .now = ntp_time_get_us(inst)};
    memcpy(ctx.public_key, inst->my_ed25519_pubkey, 32);
    memcpy(ctx.private_key, inst->my_ed25519_privkey, 32);
    struct chat_feedback_record r;
    int changed, history_changed;
    int code = chat_feedback_set_write(db, &ctx, channel, message_id, kind, data, len, &r, &changed, &history_changed);
    OPENSSL_cleanse(&ctx, sizeof(ctx));
    if (code || member_log_commit(db)) {
        fb_finish_transaction(inst, channel, -1);
        return -1;
    }
    if (out_ver) *out_ver = r.ver;
    if (changed) chat_feedback_publish(inst, channel, &r, history_changed);
    return changed;
}

/* SQL-owner bootstrap: модель ещё не обязана быть зарегистрирована. */
int chat_feedback_prepare(sqlite3* db) {
    if (!db || sqlite3_get_autocommit(db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback prepare requires caller WRITE");
        return SQLITE_MISUSE;
    }
    return chat_log_prepare(db);
}
int chat_feedback_activate(struct UTUN_INSTANCE* inst) {
    if (!inst || !inst->msync) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback activation requires Merkle runtime");
        return -1;
    }
    return chat_log_activate(inst);
}
int chat_feedback_init(struct UTUN_INSTANCE* inst) {
    if (!inst || !inst->topo_sqlite_db || db_async_can_write(inst->db_worker) || !sqlite3_get_autocommit(inst->topo_sqlite_db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "feedback legacy init requires synchronous owner outside transaction");
        return -1;
    }
    if (chat_feedback_activate(inst) < 0) return -1;
    if (sqlite3_exec(inst->topo_sqlite_db, "BEGIN IMMEDIATE /* feedback init */", NULL, NULL, NULL) != SQLITE_OK)
        return fb_db_error(inst, "-", "init begin");
    int rc = chat_feedback_prepare(inst->topo_sqlite_db);
    return fb_finish_transaction(inst, "-", rc == SQLITE_OK ? 0 : -rc);
}
