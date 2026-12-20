#include "chat_recovery.h"
#include "chat_log_priv.h"
#include "chat_event.h"
#include "chat_poll.h"
#include "../../lib/db_async.h"
#include "../../lib/strbuf.h"
#include <limits.h>

#define REVIEW_PAGE 8

/* Ставим запрет в той же транзакции, что JOIN или удаление. Более короткая копия
 * при повторном удалении не может понизить уже сохранённую границу. */
int chat_recovery_checkpoint(sqlite3* db, const char* channel, int joining) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "INSERT INTO chat_own_checkpoint(member_id,group_id,seq,hash,confirmed)"
        " SELECT i.ed25519_pubkey,c.ed25519_pubkey,coalesce(h.head_seq,0),coalesce(h.head_hash,zeroblob(32)),"
        " coalesce(r.first_seq-1,h.head_seq,0) FROM channels c JOIN local_identity i ON i.id=1"
        " LEFT JOIN member_chains h ON h.group_id=c.ed25519_pubkey AND h.member_id=i.ed25519_pubkey"
        " LEFT JOIN chat_own_review r ON r.group_id=c.ed25519_pubkey AND r.member_id=i.ed25519_pubkey"
        " WHERE c.channel_id=?1 AND c.group_type='chat' AND (?2 OR h.head_seq IS NOT NULL)"
        " ON CONFLICT(member_id,group_id) DO UPDATE SET seq=excluded.seq,hash=excluded.hash,confirmed=excluded.confirmed"
        " WHERE conflict=0 AND excluded.seq>seq AND (seq=0 OR EXISTS(SELECT 1 FROM member_log b"
        " WHERE b.group_id=chat_own_checkpoint.group_id AND b.member_id=chat_own_checkpoint.member_id"
        " AND b.seq=chat_own_checkpoint.seq AND b.block_hash=chat_own_checkpoint.hash)) RETURNING seq,confirmed", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(st, 2, joining);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "own journal checkpoint ch=%s reason=%s seq=%lld confirmed=%lld",
            channel, joining ? "JOIN" : "delete", (long long)sqlite3_column_int64(st, 0), (long long)sqlite3_column_int64(st, 1));
        rc = sqlite3_step(st);
    } else if (rc == SQLITE_DONE) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "own journal checkpoint unchanged ch=%s joining=%d", channel, joining);
    }
    return -cl_finish(db, st, rc, "save own journal checkpoint");
}

/* Не снимаем запрет из-за пустой или отстающей копии. Совпадение проверяем именно
 * в сохранённой позиции, даже если сеть уже передала более длинную цепочку. */
int chat_recovery_checked(sqlite3* db, const char* channel, int* status) {
    *status = SQLITE_OK;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "SELECT i.ed25519_pubkey,k.seq,b.block_hash=k.hash,k.conflict,r.first_seq FROM channels c JOIN local_identity i ON i.id=1"
        " LEFT JOIN chat_own_checkpoint k ON k.group_id=c.ed25519_pubkey AND k.member_id=i.ed25519_pubkey"
        " LEFT JOIN chat_own_review r ON r.group_id=c.ed25519_pubkey AND r.member_id=i.ed25519_pubkey"
        " LEFT JOIN member_log b ON b.group_id=k.group_id AND b.member_id=k.member_id AND b.seq=k.seq"
        " WHERE c.channel_id=?1", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc != SQLITE_ROW) return cl_finish(db, st, rc, "read own journal checkpoint");
    if (sqlite3_column_int64(st, 3)) *status = SQLITE_AUTH;
    else if (sqlite3_column_int64(st, 4)) *status = SQLITE_BUSY;
    if (*status == SQLITE_AUTH || sqlite3_column_type(st, 1) == SQLITE_NULL)
        return cl_finish(db, st, SQLITE_DONE, "own journal status");
    uint8_t member[32];
    if (sqlite3_column_bytes(st, 0) != sizeof(member)) return cl_finish(db, st, SQLITE_CORRUPT, "checkpoint member");
    memcpy(member, sqlite3_column_blob(st, 0), sizeof(member));
    uint64_t seq = (uint64_t)sqlite3_column_int64(st, 1);
    int missing = sqlite3_column_type(st, 2) == SQLITE_NULL, matches = sqlite3_column_int(st, 2);
    int code = cl_finish(db, st, SQLITE_DONE, "read own journal checkpoint");
    if (code) return code;
    if (seq && missing) {
        *status = SQLITE_BUSY_RECOVERY;
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "own journal still waiting for checkpoint ch=%s seq=%llu", channel, (unsigned long long)seq);
        return 0;
    }
    if (seq && !matches) {
        *status = SQLITE_AUTH;
        return chat_recovery_conflict(db, channel, member, seq);
    }
    rc = sqlite3_prepare_v2(db, "DELETE FROM chat_own_checkpoint WHERE member_id=?1"
        " AND group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?2)", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, member, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 2, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    code = cl_finish(db, st, rc, "release own journal checkpoint");
    if (!code) DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "own journal checkpoint verified ch=%s seq=%llu", channel, (unsigned long long)seq);
    return code ? code : *status == SQLITE_BUSY;
}

/* Решение о ключе не разрешает подписывать продолжение конфликтующей цепочки. */
int chat_recovery_conflict(sqlite3* db, const char* channel, const uint8_t member[32], uint64_t seq) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "INSERT INTO chat_own_checkpoint(member_id,group_id,seq,hash,confirmed,conflict)"
        " SELECT ?1,c.ed25519_pubkey,0,zeroblob(32),0,?3 FROM channels c JOIN local_identity i ON i.id=1"
        " WHERE c.channel_id=?2 AND i.ed25519_pubkey=?1"
        " ON CONFLICT(member_id,group_id) DO UPDATE SET conflict=excluded.conflict,acknowledged=0"
        " WHERE conflict=0 OR conflict>excluded.conflict", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, member, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 2, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)seq);
    if (!rc) rc = sqlite3_step(st);
    int code = cl_finish(db, st, rc, "record own journal conflict");
    if (code || !sqlite3_changes(db)) return code;
    DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal conflict ch=%s seq=%llu signing disabled, key decision required",
        channel, (unsigned long long)seq);
    return 1;
}

int chat_recovery_note(sqlite3* db, const struct member_log_record* block) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "INSERT INTO chat_own_review(member_id,group_id,first_seq,last_seq)"
        " SELECT ?1,?2,?3,?3 FROM local_identity WHERE id=1 AND ed25519_pubkey=?1"
        " AND NOT EXISTS(SELECT 1 FROM chat_own_checkpoint WHERE member_id=?1 AND group_id=?2 AND (confirmed>=?3 OR conflict>0))"
        " ON CONFLICT(member_id,group_id) DO UPDATE SET last_seq=excluded.last_seq", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, block->member, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, block->group_ed, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)block->seq);
    if (!rc) rc = sqlite3_step(st);
    int recorded = rc == SQLITE_DONE && sqlite3_changes(db) != 0;
    int code = cl_finish(db, st, rc, "stage recovered own action");
    if (!code && recorded) DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "recovered own CHAT action ch=%s seq=%llu action=%u",
        block->channel, (unsigned long long)block->seq, block->body[0]);
    return code ? code : recorded;
}

static int write_status(sqlite3* db, const char* channel, const uint8_t member[32]) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "SELECT EXISTS(SELECT 1 FROM chat_compromised_keys WHERE member_id=?1),"
        " EXISTS(SELECT 1 FROM chat_own_review WHERE member_id=?1 AND group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?2)),"
        " (SELECT conflict FROM chat_own_checkpoint WHERE member_id=?1 AND group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?2))",
        -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, member, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 2, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    int status = SQLITE_OK;
    if (rc == SQLITE_ROW) {
        if (sqlite3_column_int(st, 0) || sqlite3_column_int64(st, 2)) status = SQLITE_AUTH;
        else if (sqlite3_column_type(st, 2) != SQLITE_NULL) status = SQLITE_BUSY_RECOVERY;
        else if (sqlite3_column_int(st, 1)) status = SQLITE_BUSY;
        rc = SQLITE_DONE;
    }
    int code = cl_finish(db, st, rc, "own journal permission");
    return code ? -code : status;
}

int chat_recovery_check_key(sqlite3* db, const uint8_t member[32]) {
    return write_status(db, NULL, member);
}

int chat_recovery_write_allowed(sqlite3* db, const char* channel, const uint8_t member[32]) {
    int rc = write_status(db, channel, member);
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal write blocked ch=%s member=%s rc=%d", channel,
        sc_public_key_hex(member, (char[65]){0}), rc);
    return rc;
}

struct review_page {
    char channel[65], name[256];
    uint64_t first, through, last;
    int conflict; /* Подтверждение конфликта не разрешает подпись в этой группе. */
};

/* Конфликт имеет приоритет над подтверждением обычных действий. */
static int pending(sqlite3* db, const uint8_t member[32], const char* channel, struct review_page* page) {
    memset(page, 0, sizeof(*page));
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "WITH pending(group_id,first,last,conflict) AS ("
        " SELECT group_id,conflict,conflict,1 FROM chat_own_checkpoint WHERE member_id=?1 AND conflict>0 AND acknowledged=0"
        " UNION ALL SELECT r.group_id,r.first_seq,r.last_seq,0 FROM chat_own_review r WHERE r.member_id=?1"
        " AND NOT EXISTS(SELECT 1 FROM chat_own_checkpoint k WHERE k.group_id=r.group_id AND k.member_id=?1))"
        " SELECT c.channel_id,c.name,p.first,p.last,p.conflict FROM pending p JOIN channels c ON c.ed25519_pubkey=p.group_id"
        " WHERE ?2 IS NULL OR c.channel_id=?2 ORDER BY p.conflict DESC,p.group_id LIMIT 1", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, member, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 2, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char* key = (const char*)sqlite3_column_text(st, 0);
        const char* name = (const char*)sqlite3_column_text(st, 1);
        if (!key || !chat_channel_valid(key) || !name) rc = SQLITE_CORRUPT;
        else {
            strcpy(page->channel, key);
            snprintf(page->name, sizeof(page->name), "%s", name);
            page->first = (uint64_t)sqlite3_column_int64(st, 2);
            page->last = (uint64_t)sqlite3_column_int64(st, 3);
            page->conflict = sqlite3_column_int(st, 4);
            page->through = page->last - page->first < REVIEW_PAGE ? page->last : page->first + REVIEW_PAGE - 1;
            rc = SQLITE_DONE;
        }
    }
    return -cl_finish(db, st, rc, "read pending own actions");
}

static int preview_target(sqlite3* db, const struct member_log_record* block, struct strbuf* preview) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "SELECT substr(json_extract(CAST(substr(body,58) AS TEXT),'$.d'),1,160) FROM member_log"
        " WHERE group_id=?1 AND scope_id=?2 AND substr(body,1,1)=x'01'"
        " AND json_extract(CAST(substr(body,58) AS TEXT),'$.ct') IN('text','text/plain') LIMIT 1", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, block->group_ed, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, block->scope, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char* text = (const char*)sqlite3_column_text(st, 0);
        rc = text && *text && strbuf_addf(preview, "%s%s", preview->len ? "\n" : "", text) < 0 ? SQLITE_NOMEM : SQLITE_DONE;
    }
    return -cl_finish(db, st, rc, "preview recovered action target");
}

static int action_preview(sqlite3* db, const struct member_log_record* block, const char** action, struct strbuf* preview) {
    switch (block->body[0]) {
    case MEMBER_LOG_INVITATION:
        *action = "invitation";
        return SQLITE_OK;
    case CL_FEEDBACK: {
        struct chat_feedback_record feedback;
        if (cl_decode_feedback(block, &feedback)) return SQLITE_CORRUPT;
        if (feedback.kind == CHAT_FEEDBACK_REACTION) {
            uint8_t ids[CHAT_REACTION_SELECTED_MAX];
            size_t count;
            if (chat_reactions_decode(feedback.data, feedback.data_len, ids, &count)) return SQLITE_CORRUPT;
            *action = count ? "reaction" : "remove_reaction";
            if (count && strbuf_addf(preview, "%s", chat_reaction_emoji(ids[0])) < 0) return SQLITE_NOMEM;
            return preview_target(db, block, preview);
        } else {
            struct chat_poll_answer answer;
            if (chat_answer_decode(feedback.data, feedback.data_len, &answer)) return SQLITE_CORRUPT;
            *action = answer.count || answer.custom[0] ? "vote" : "remove_vote";
            struct chat_poll poll;
            int is_poll = 0;
            if (chat_poll_target(db, block->channel, block->scope, &poll, &is_poll) < 0) is_poll = 0;
            if (is_poll && strbuf_addf(preview, "%s", poll.question) < 0) return SQLITE_NOMEM;
            for (unsigned i = 0; i < answer.count; i++) {
                if (is_poll && answer.choices[i] < poll.option_count) {
                    if (strbuf_addf(preview, "\n%s", poll.options[answer.choices[i]]) < 0) return SQLITE_NOMEM;
                } else if (strbuf_addf(preview, "%s#%u", preview->len ? "\n" : "", answer.choices[i] + 1) < 0) return SQLITE_NOMEM;
            }
            if (answer.custom[0] && strbuf_addf(preview, "%s%s", preview->len ? "\n" : "", answer.custom) < 0) return SQLITE_NOMEM;
        }
        return SQLITE_OK;
    }
    case CL_DELETE:
        *action = "delete";
        return preview_target(db, block, preview);
    default: break;
    }
    struct db_sync_record message;
    if (cl_decode_message(block, &message)) return SQLITE_CORRUPT;
    *action = message.action == CL_CREATE ? "message" : "edit";
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT json_extract(?1,'$.ct'),json_extract(?1,'$.d'),json_extract(?1,'$.fn')", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, message.data, (int)message.size, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char* type = (const char*)sqlite3_column_text(st, 0);
        const char* text = (const char*)sqlite3_column_text(st, 1);
        const char* filename = (const char*)sqlite3_column_text(st, 2);
        rc = SQLITE_DONE;
        if (type && !strcmp(type, "poll") && text && !strncmp(text, "b64:", 4)) {
            uint8_t wire[CHAT_POLL_WIRE_MAX];
            struct chat_poll poll;
            size_t size = b64_decode(text + 4, strlen(text + 4), wire, sizeof(wire));
            *action = "poll";
            if (size && !chat_poll_decode(wire, size, &poll)) {
                if (strbuf_addf(preview, "%s", poll.question) < 0) rc = SQLITE_NOMEM;
                for (unsigned i = 0; rc == SQLITE_DONE && i < poll.option_count; i++)
                    if (strbuf_addf(preview, "\n%s", poll.options[i]) < 0) rc = SQLITE_NOMEM;
            } else {
                DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal poll preview unavailable ch=%s seq=%llu", block->channel,
                    (unsigned long long)block->seq);
            }
        } else if (type && (!strcmp(type, "text/plain") || !strcmp(type, "text"))) {
            if (text && strbuf_addf(preview, "%s", text) < 0) rc = SQLITE_NOMEM;
        } else if (type) {
            *action = "attachment";
            if (strbuf_addf(preview, "%s", filename ? filename : type) < 0) rc = SQLITE_NOMEM;
        }
    }
    return -cl_finish(db, st, rc, "decode own action preview");
}

static int review_action(sqlite3* db, const uint8_t member[32], const struct review_page* page, uint64_t seq, struct strbuf* out) {
    struct member_log_record block;
    uint8_t wire[MEMBER_LOG_WIRE_MAX];
    size_t size = sizeof(wire);
    if (member_log_get(db, page->channel, member, seq, wire, &size) != 1 ||
        member_log_decode(wire, size, member, &block)) return SQLITE_CORRUPT;
    strcpy(block.channel, page->channel);
    struct strbuf preview = strbuf_new();
    const char* action = NULL;
    int rc = action_preview(db, &block, &action, &preview);
    if (!rc && (strbuf_addf(out, "%s{\"seq\":\"%llu\",\"action\":\"%s\",\"target\":\"%s\",\"preview\":",
            seq == page->first ? "" : ",", (unsigned long long)seq, action, sc_public_key_hex(block.scope, (char[65]){0})) < 0 ||
        strbuf_add_json_string(out, strbuf_str(&preview)) || strbuf_addf(out, "}") < 0)) rc = SQLITE_NOMEM;
    strbuf_free(&preview);
    return rc;
}

static int review_snapshot(sqlite3* db, const uint8_t member[32], struct strbuf* out) {
    struct review_page page;
    int rc = pending(db, member, NULL, &page);
    if (rc) return rc;
    if (!page.first) return strbuf_addf(out, "{\"state\":\"idle\"}") < 0 ? SQLITE_NOMEM : SQLITE_OK;
    if (strbuf_addf(out, "{\"state\":\"review\",\"channel\":\"%s\",\"first\":\"%llu\",\"through\":\"%llu\",\"conflict\":%s,\"name\":",
            page.channel, (unsigned long long)page.first, (unsigned long long)page.through, page.conflict ? "true" : "false") < 0 ||
        strbuf_add_json_string(out, page.name) || strbuf_addf(out, ",\"actions\":[") < 0) return SQLITE_NOMEM;
    if (!page.conflict)
        for (uint64_t seq = page.first; !rc && seq <= page.through; seq++) rc = review_action(db, member, &page, seq, out);
    if (!rc && strbuf_addf(out, "]}") < 0) rc = SQLITE_NOMEM;
    return rc;
}

struct review_job {
    struct chat_review_request request;
    uint64_t generation;
    uint8_t member[32];
    struct strbuf snapshot;
    int blocked;
    int confirmed; /* Подтверждена последняя страница, можно продолжить отложенные команды. */
};

static int review_decide(sqlite3* db, struct review_job* job) {
    const struct chat_review_request* request = &job->request;
    struct review_page page;
    int rc = pending(db, job->member, request->channel, &page);
    if (rc) return rc;
    /* Если после показа пришли новые блоки, подтверждаем только показанную страницу. */
    if (page.first != request->first || request->last < page.first || request->last > page.through) return SQLITE_BUSY;
    sqlite3_stmt* st = NULL;
    if (request->action == CHAT_REVIEW_REJECT) {
        rc = sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO chat_compromised_keys VALUES(?1)", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_blob(st, 1, job->member, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        rc = -cl_finish(db, st, rc, "block compromised own key");
        if (!rc) job->blocked = 1;
        return rc;
    }
    if (page.conflict != (request->action == CHAT_REVIEW_KEEP_KEY)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal decision no longer matches page ch=%s conflict=%d", page.channel, page.conflict);
        return SQLITE_BUSY;
    }
    if (page.conflict) {
        rc = sqlite3_prepare_v2(db, "UPDATE chat_own_checkpoint SET acknowledged=1 WHERE member_id=?1"
            " AND group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?2) AND conflict=?3", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_blob(st, 1, job->member, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_text(st, 2, page.channel, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)page.first);
        if (!rc) rc = sqlite3_step(st);
        return -cl_finish(db, st, rc, "acknowledge journal conflict");
    }
    job->confirmed = request->last == page.last;
    const char* sql = job->confirmed
        ? "DELETE FROM chat_own_review WHERE member_id=?1 AND group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?2)"
        : "UPDATE chat_own_review SET first_seq=?3 WHERE member_id=?1 AND group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?2)";
    rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, job->member, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 2, page.channel, -1, SQLITE_STATIC);
    if (!rc && request->last != page.last) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)(request->last + 1));
    if (!rc) rc = sqlite3_step(st);
    return -cl_finish(db, st, rc, "confirm own actions");
}

static int review_work(sqlite3* db, void* arg) {
    struct review_job* job = arg;
    return job->request.action == CHAT_REVIEW_REFRESH ? review_snapshot(db, job->member, &job->snapshot) : review_decide(db, job);
}

static int review_current(void* arg) {
    struct review_job* job = arg;
    struct UTUN_INSTANCE* inst = job->request.inst;
    return !inst->destroying && inst->running && inst->chat_content_started && chat_core_generation(inst) == job->generation;
}

static void review_done(void* arg, const struct db_async_result* result) {
    struct review_job* job = arg;
    struct UTUN_INSTANCE* inst = job->request.inst;
    if (result->status) DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal review ch=%s action=%d status=%d rc=%d: %s",
        job->request.channel, job->request.action, result->status, result->sqlite_code, result->message);
    if (!result->status && job->blocked) {
        const char notice[] = "{\"state\":\"blocked\"}";
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own key blocked by user member=%s ch=%s",
            sc_public_key_hex(job->member, (char[65]){0}), job->request.channel);
        if (!inst->destroying) {
            inst->identity_compromised = 1;
            chat_core_quiesce(inst);
            utun_instance_stop(inst);
            chat_event_post(inst, CHAT_EVT_OWN_REVIEW, (const uint8_t*)notice, sizeof(notice) - 1);
        }
        return;
    }
    if (!review_current(job)) return;
    if (!result->status && job->request.action != CHAT_REVIEW_REFRESH) {
        DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "own journal decision saved ch=%s action=%d through=%llu confirmed=%d",
            job->request.channel, job->request.action, (unsigned long long)job->request.last, job->confirmed);
        chat_recovery_publish(inst);
        chat_event_post_access_changed(inst, job->request.channel);
        if (job->confirmed || job->request.action == CHAT_REVIEW_KEEP_KEY)
            db_sync_own_decision(inst, job->request.channel, job->confirmed);
        return;
    }
    const char* json = result->status ? "{\"state\":\"error\"}" : strbuf_str(&job->snapshot);
    chat_event_post(inst, CHAT_EVT_OWN_REVIEW, (const uint8_t*)json, (int)strlen(json));
}

static void review_free(void* arg) {
    struct review_job* job = arg;
    strbuf_free(&job->snapshot);
    u_free(job);
}

static void review_submit(const struct chat_review_request* request) {
    struct UTUN_INSTANCE* inst = request->inst;
    if (!inst || !inst->chat_content_started || inst->destroying || request->action < CHAT_REVIEW_REFRESH ||
        request->action > CHAT_REVIEW_KEEP_KEY || (request->action && (!chat_channel_valid(request->channel) ||
            !request->first || request->last < request->first || request->last > INT64_MAX))) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "own journal review request rejected action=%d", request->action);
        return;
    }
    struct review_job* job = u_calloc(1, sizeof(*job));
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "own journal review allocation failed"); return; }
    job->request = *request;
    job->generation = chat_core_generation(inst);
    memcpy(job->member, inst->my_ed25519_pubkey, 32);
    if (db_async_can_write(inst->db_worker)) {
        db_async_run(inst->db_worker, &(struct db_async_task){.name="chat-own-review",
            .mode=request->action ? DB_ASYNC_WRITE : DB_ASYNC_READ, .work=review_work,
            .guard=review_current, .done=review_done, .cleanup=review_free, .data=job});
        return;
    }
    sqlite3* db = inst->topo_sqlite_db;
    int rc = db ? -cl_exec(db, request->action ? "BEGIN IMMEDIATE" : "BEGIN") : SQLITE_MISUSE;
    if (!rc) {
        rc = review_work(db, job);
        if (!rc) rc = -cl_exec(db, "COMMIT");
        if (rc && !sqlite3_get_autocommit(db) && cl_exec(db, "ROLLBACK")) utun_instance_stop(inst);
    }
    review_done(job, &(struct db_async_result){.status=rc ? DB_ASYNC_SQL : 0, .sqlite_code=rc});
    review_free(job);
}

void chat_recovery_publish(struct UTUN_INSTANCE* inst) {
    if (inst && inst->chat_content_started && !inst->destroying)
        review_submit(&(struct chat_review_request){.inst=inst});
}

void chat_recovery_trampoline(void* data) {
    struct chat_review_request* request = data;
    review_submit(request);
    u_free(request);
}
