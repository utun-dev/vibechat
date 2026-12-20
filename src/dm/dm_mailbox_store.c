#include "dm_mailbox_store.h"
#include "dm_store.h"
#include "../chat/chat_setting.h"
#include "../transport_layer/secure_channel.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include "../../lib/platform_compat.h"
#ifndef _WIN32
#include <sys/statvfs.h>
#include <errno.h>
#endif
#include <string.h>
#include <stdio.h>
#include <openssl/sha.h>

/* Настройки читаются исключительно в loop. */
struct dm_mail_limits dm_mail_limits_read(struct UTUN_INSTANCE* inst) {
    return (struct dm_mail_limits){.bytes=(int64_t)chat_setting_get_int(inst, "dm_mailbox_mb", 64) * 1048576,
        .jobs=chat_setting_get_int(inst, "dm_mailbox_jobs", 16384)};
}

/* Корень dm_media и SQLite находятся в db_path. Резервируем даже ещё не записанные байты M.
 * Остаток проверяется до commit. При последующей ошибке записи всё равно нужен rollback. */
int dm_mail_disk_room(sqlite3* db, struct dm_mail_limits* limits) {
    const char* path = sqlite3_db_filename(db, "main");
    if (!path || !*path) return SQLITE_OK; /* SQLite в памяти. */
    uint64_t available;
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (n <= 0) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM disk check: invalid database path"); return SQLITE_ERROR; }
    wchar_t* directory = u_malloc((size_t)n * sizeof(*directory));
    if (!directory) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM disk check: path allocation failed"); return SQLITE_NOMEM; }
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, directory, n);
    while (length && directory[length-1] != L'/' && directory[length-1] != L'\\') length--;
    directory[length] = 0;
    ULARGE_INTEGER bytes;
    if (!length || !GetDiskFreeSpaceExW(directory, &bytes, NULL, NULL)) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM disk check failed error=%lu", (unsigned long)GetLastError()); u_free(directory); return SQLITE_ERROR;
    }
    u_free(directory); available = bytes.QuadPart;
#else
    struct statvfs fs;
    if (statvfs(path, &fs)) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM disk check failed: %s", strerror(errno)); return SQLITE_ERROR;
    }
    uint64_t block = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    available = block && fs.f_bavail > UINT64_MAX / block ? UINT64_MAX : (uint64_t)fs.f_bavail * block;
#endif
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT coalesce(sum(cipher_size),0) FROM dm_custody WHERE ready=0", -1, &st, NULL);
    if (!rc) rc = sqlite3_step(st);
    int64_t reserved = rc == SQLITE_ROW ? sqlite3_column_int64(st, 0) : -1;
    int final = sqlite3_finalize(st);
    if (rc != SQLITE_ROW || final || reserved < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM disk reservation read failed rc=%d final=%d", rc, final); return SQLITE_ERROR;
    }
    const uint64_t margin = 16u * 1048576u;
    if (available < margin || (uint64_t)reserved > available - margin) {
        limits->full = 1;
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM disk low free=%llu reserved=%lld margin=%llu",
            (unsigned long long)available, (long long)reserved, (unsigned long long)margin);
        return SQLITE_CONSTRAINT;
    }
    return SQLITE_OK;
}

/* Считаем фактические строки в том же снимке WRITE. После rollback/restart не нужен отдельный счётчик.
 * 192 байта на ключи и метаданные доставки. Для файла резервируем обе квитанции каждого устройства,
 * итоговый факт и до 16 назначений M, включая ранее отклонённые. */
int dm_mail_quota(sqlite3* db, struct dm_mail_limits* limits, const uint8_t sender[32], const uint8_t recipient[32]) {
    if (!db || sqlite3_get_autocommit(db) || !limits || !sender || !recipient || limits->bytes <= 0 || limits->jobs <= 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox quota: missing WRITE/limits/identity"); return SQLITE_MISUSE;
    }
    limits->full = 0;
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db,
        "WITH jobs(a,b,n) AS (SELECT sender,recipient,192+max(length(msg),?3) FROM dm_pending_messages"
        " UNION ALL SELECT sender,NULL,192+length(receipt) FROM dm_mail_receipts"
        " UNION ALL SELECT j.author,j.recipient_ed,512+coalesce(length(j.body),0)"
        " +512*(SELECT count(*) FROM dm_file_targets WHERE id=j.id)"
        " +128*16 FROM dm_media_jobs j)"
        " SELECT sum(n),count(*),sum(n) FILTER(WHERE a=?1),count(*) FILTER(WHERE a=?1),"
        " sum(n) FILTER(WHERE b=?2),count(*) FILTER(WHERE b=?2) FROM jobs", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, sender, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, recipient, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(st, 3, DM_RECEIPT_SIZE);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        static const char* const scope[] = {"total", "sender", "recipient"};
        for (int i = 0; i < 3; i++) {
            int64_t bytes = sqlite3_column_int64(st, i * 2), jobs = sqlite3_column_int64(st, i * 2 + 1);
            int64_t max_bytes = i ? limits->bytes / 4 : limits->bytes;
            int64_t max_jobs = i ? (limits->jobs + 3) / 4 : limits->jobs;
            if (bytes > max_bytes || jobs > max_jobs) {
                limits->full = 1;
                DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox full scope=%s bytes=%lld/%lld jobs=%lld/%lld sender=%s recipient=%s",
                    scope[i], (long long)bytes, (long long)max_bytes, (long long)jobs, (long long)max_jobs,
                    sc_public_key_hex(sender, (char[65]){0}), sc_public_key_hex(recipient, (char[65]){0}));
                break;
            }
            DEBUG_TRACE(DEBUG_CATEGORY_DM, "DM mailbox quota scope=%s bytes=%lld/%lld jobs=%lld/%lld",
                scope[i], (long long)bytes, (long long)max_bytes, (long long)jobs, (long long)max_jobs);
        }
        rc = SQLITE_OK;
    }
    int final = sqlite3_finalize(st); if (!rc) rc = final;
    if (rc) {
        limits->full = 0;
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox quota lookup failed rc=%d: %s", rc, sqlite3_errmsg(db));
    }
    return rc ? rc : limits->full ? SQLITE_CONSTRAINT : dm_mail_disk_room(db, limits);
}

/* Замена тела на квитанцию атомарна. Проверять hash даже при повторе. */
int dm_mail_receipt_apply(sqlite3* db, const uint8_t receipt[DM_RECEIPT_SIZE], struct dm_mail_receipt_update* out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!db || !receipt || !out || sqlite3_get_autocommit(db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox receipt WRITE: invalid database/receipt/output or no transaction"); return SQLITE_MISUSE;
    }
    int rc = dm_store_verify_receipt(db, receipt, NULL, 0); if (rc != SQLITE_OK) return rc;
    struct dm_mail_receipt_update update = {0}; sqlite3_stmt* st = NULL;
    memcpy(&update.seq, receipt + 16, 8); update.author = dm_wire_node_id(receipt + DM_FACT_AUTHOR_OFF);
    update.recipient = dm_wire_node_id(receipt + DM_FACT_RECIPIENT_OFF);
    const char* stage = "pending prepare";
    rc = sqlite3_prepare_v2(db, "SELECT msg FROM dm_pending_messages WHERE recipient=? AND sender=? AND seq=?", -1, &st, NULL);
    if (rc != SQLITE_OK) goto error;
    stage = "pending bind"; rc = sqlite3_bind_blob(st, 1, receipt + DM_FACT_RECIPIENT_OFF, 32, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
    rc = sqlite3_bind_blob(st, 2, receipt + DM_FACT_AUTHOR_OFF, 32, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
    rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)update.seq); if (rc != SQLITE_OK) goto error;
    stage = "pending step"; rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        update.known = 1;
        stage = "pending body type/size"; rc = SQLITE_CORRUPT;
        if (sqlite3_column_type(st, 0) != SQLITE_BLOB || sqlite3_column_bytes(st, 0) <= 0 ||
            sqlite3_column_bytes(st, 0) > DM_BODY_MAX) goto error;
        const uint8_t* body = sqlite3_column_blob(st, 0); if (!body) { rc = SQLITE_NOMEM; goto error; }
        stage = "pending exact body";
        rc = dm_store_verify_receipt(db, receipt, body, (size_t)sqlite3_column_bytes(st, 0)); if (rc != SQLITE_OK) goto error;
    } else if (rc != SQLITE_DONE) goto error;
    stage = "pending finalize"; rc = sqlite3_finalize(st); st = NULL; if (rc != SQLITE_OK) goto error;
    if (!update.known) {
        stage = "existing receipt";
        rc = sqlite3_prepare_v2(db, "SELECT receipt FROM dm_mail_receipts WHERE recipient=? AND sender=? AND seq=?", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_blob(st, 1, receipt + DM_FACT_RECIPIENT_OFF, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, receipt + DM_FACT_AUTHOR_OFF, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)update.seq);
        if (!rc) rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            const void* saved = sqlite3_column_blob(st, 0);
            if (!saved || sqlite3_column_bytes(st, 0) != DM_RECEIPT_SIZE || memcmp(saved, receipt, DM_RECEIPT_SIZE)) {
                rc = SQLITE_AUTH; goto error;
            }
            update.known = 1;
        } else if (rc != SQLITE_DONE) goto error;
        rc = sqlite3_finalize(st); st = NULL; if (rc) goto error;
        if (!update.known) DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM mailbox ignored receipt without assignment seq=%llu", (unsigned long long)update.seq);
        *out = update; return SQLITE_OK;
    }
    stage = "tombstone prepare";
    rc = sqlite3_prepare_v2(db, "INSERT INTO dm_mail_receipts(recipient,sender,seq,receipt) VALUES(?,?,?,?)"
        " ON CONFLICT(recipient,sender,seq) DO UPDATE SET receipt=excluded.receipt"
        " WHERE dm_mail_receipts.receipt=excluded.receipt", -1, &st, NULL); if (rc != SQLITE_OK) goto error;
    stage = "tombstone bind"; rc = sqlite3_bind_blob(st, 1, receipt + DM_FACT_RECIPIENT_OFF, 32, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
    rc = sqlite3_bind_blob(st, 2, receipt + DM_FACT_AUTHOR_OFF, 32, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
    rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)update.seq); if (rc != SQLITE_OK) goto error;
    rc = sqlite3_bind_blob(st, 4, receipt, DM_RECEIPT_SIZE, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
    stage = "tombstone step"; rc = sqlite3_step(st); if (rc != SQLITE_DONE) goto error;
    if (sqlite3_changes(db) != 1) { stage = "conflicting stored receipt"; rc = SQLITE_AUTH; goto error; }
    stage = "tombstone finalize"; rc = sqlite3_finalize(st); st = NULL; if (rc != SQLITE_OK) goto error;
    stage = "pending delete prepare";
    rc = sqlite3_prepare_v2(db, "DELETE FROM dm_pending_messages WHERE recipient=? AND sender=? AND seq=?", -1, &st, NULL);
    if (rc != SQLITE_OK) goto error;
    stage = "pending delete bind"; rc = sqlite3_bind_blob(st, 1, receipt + DM_FACT_RECIPIENT_OFF, 32, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
    rc = sqlite3_bind_blob(st, 2, receipt + DM_FACT_AUTHOR_OFF, 32, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
    rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)update.seq); if (rc != SQLITE_OK) goto error;
    stage = "pending delete step"; rc = sqlite3_step(st); if (rc != SQLITE_DONE) goto error;
    update.removed = sqlite3_changes(db) != 0;
    stage = "pending delete finalize"; rc = sqlite3_finalize(st); st = NULL; if (rc != SQLITE_OK) goto error;
    *out = update; return SQLITE_OK;
error:
    DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox receipt WRITE: author=%016llx recipient=%016llx seq=%llu stage=%s rc=%d: %s",
        (unsigned long long)update.author, (unsigned long long)update.recipient, (unsigned long long)update.seq, stage, rc,
        (sqlite3_errcode(db) & 255) == (rc & 255) ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    int final = sqlite3_finalize(st);
    if (final != SQLITE_OK) DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox receipt cleanup finalize rc=%d", final);
    return rc;
}

/* После подтверждённого приёма удаляем и квитанцию. Между этими действиями нет commit. */
static int mail_final(sqlite3* db, struct dm_mail_control* c) {
    const uint8_t* r = c->input;
    if (memcmp(c->peer, r + DM_FACT_AUTHOR_OFF, 32)) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM FINAL rejected: sender differs from author"); return SQLITE_AUTH;
    }
    struct dm_mail_receipt_update result;
    int rc = dm_mail_receipt_apply(db, r, &result); if (rc) return rc;
    if (result.known) {
        sqlite3_stmt* st = NULL;
        rc = sqlite3_prepare_v2(db, "DELETE FROM dm_mail_receipts WHERE recipient=? AND sender=? AND seq=? AND receipt=?", -1, &st, NULL);
        if (!rc) rc = sqlite3_bind_blob(st, 1, r + DM_FACT_RECIPIENT_OFF, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 2, c->peer, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_int64(st, 3, (sqlite3_int64)result.seq);
        if (!rc) rc = sqlite3_bind_blob(st, 4, r, DM_RECEIPT_SIZE, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        int final = sqlite3_finalize(st);
        if (rc == SQLITE_DONE) rc = sqlite3_changes(db) == 1 ? final : SQLITE_CONSTRAINT;
        if (rc) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM FINAL delete failed rc=%d: %s", rc, sqlite3_errmsg(db)); return rc; }
    }
    c->reply.cmd = MB_CLOSED; c->reply.size = MB_STORED_SIZE;
    memcpy(c->reply.data, r + 8, 16);
    memcpy(c->reply.data + MB_STORED_RECIPIENT_OFF, r + DM_FACT_RECIPIENT_OFF, 64);
    DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM FINAL author=%016llx seq=%llu released=%d",
        (unsigned long long)result.author, (unsigned long long)result.seq, result.known);
    return SQLITE_OK;
}

/* Ключ запроса одинаков для S и A. Маршрут не участвует в поиске. */
static int mail_position(sqlite3* db, sqlite3_stmt** st, const char* sql, const uint8_t sender[32], const uint8_t* fact) {
    uint64_t seq; memcpy(&seq, fact + 8, 8);
    int rc = sqlite3_prepare_v2(db, sql, -1, st, NULL);
    if (!rc) rc = sqlite3_bind_blob(*st, 1, sender, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(*st, 2, fact + MB_STORED_RECIPIENT_OFF, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(*st, 3, (sqlite3_int64)seq);
    return rc;
}

/* Уже принятую позицию можно узнать при любой заполненности. CHECK никогда не создаёт разрешение. */
static int mail_probe(sqlite3* db, struct dm_mail_control* c) {
    sqlite3_stmt* st = NULL;
    int rc = mail_position(db, &st,
        "SELECT msg,NULL FROM dm_pending_messages WHERE sender=?1 AND recipient=?2 AND seq=?3"
        " UNION ALL SELECT NULL,receipt FROM dm_mail_receipts WHERE sender=?1 AND recipient=?2 AND seq=?3", c->peer, c->input);
    if (!rc) rc = sqlite3_step(st);
    struct dm_mail_reply* out = &c->reply;
    memcpy(out->data, c->input, MB_TICKET_SIZE);
    if (rc == SQLITE_DONE) {
        out->cmd = c->cmd == MB_OFFER ? MB_GRANT : c->cmd == MB_CHECK ? MB_EMPTY : 0;
        out->size = MB_TICKET_SIZE; rc = SQLITE_OK;
    } else if (rc == SQLITE_ROW) {
        const uint8_t* body = sqlite3_column_blob(st, 0);
        const uint8_t* receipt = sqlite3_column_blob(st, 1);
        int size = sqlite3_column_bytes(st, 0);
        rc = SQLITE_CONSTRAINT;
        if (body && size >= 16 && size <= DM_BODY_MAX) {
            uint8_t hash[32]; SHA256(body, (size_t)size, hash);
            if (!memcmp(hash, c->input + MB_STORED_HASH_OFF, 32) && !memcmp(body, c->input, 16)) {
                out->cmd = MB_STORED; out->size = MB_STORED_SIZE; rc = SQLITE_OK;
            }
        } else if (receipt && sqlite3_column_bytes(st, 1) == DM_RECEIPT_SIZE &&
                   !memcmp(receipt + 8, c->input, 16) && !memcmp(receipt + DM_FACT_AUTHOR_OFF, c->peer, 32) &&
                   !memcmp(receipt + DM_FACT_RECIPIENT_OFF, c->input + MB_STORED_RECIPIENT_OFF, 64)) {
            out->cmd = MB_RECEIPT; out->size = DM_RECEIPT_SIZE; memcpy(out->data, receipt, out->size); rc = SQLITE_OK;
        }
    }
    int final = sqlite3_finalize(st); return rc ? rc : final;
}

/* A перечитывает тело в том же WRITE, где запоминает возможного хранителя. До commit ничего не отправляется. */
static int mail_reserve(sqlite3* db, struct dm_mail_control* c, const char* conv) {
    sqlite3_stmt* st = NULL;
    int rc = mail_position(db, &st,
        "SELECT o.body FROM dm_outbox o JOIN dm_conversations v USING(conv_id) LEFT JOIN dm_history h USING(conv_id)"
        " JOIN dm_delivery d ON d.conv_id=o.conv_id AND d.seq=o.seq"
        " WHERE d.author=?1 AND d.recipient=?2 AND d.seq=?3 AND o.conv_id=?4 AND d.receipt IS NULL"
        " AND v.closed=0 AND COALESCE(h.hidden,0)=0", c->self, c->input);
    if (!rc) rc = sqlite3_bind_text(st, 4, conv, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_DONE) {
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM GRANT no longer needed conv=%s", conv);
        return sqlite3_finalize(st);
    }
    struct dm_message_view v;
    const uint8_t* body = rc == SQLITE_ROW ? sqlite3_column_blob(st, 0) : NULL;
    int size = body ? sqlite3_column_bytes(st, 0) : 0;
    uint8_t hash[32];
    if (rc == SQLITE_ROW) {
        rc = SQLITE_CONSTRAINT;
        if (size > 0 && size <= DM_BODY_MAX && !dm_message_parse(body, (size_t)size, &v) && v.size == (size_t)size &&
            !memcmp(body, c->input, 16) && !memcmp(v.author_ed, c->self, 32)) {
            SHA256(body, v.size, hash);
            const uint8_t* target = c->input + MB_STORED_RECIPIENT_OFF;
            if (!memcmp(hash, c->input + MB_STORED_HASH_OFF, 32))
                rc = dm_store_verify_message_for(db, dm_wire_node_id(target), target, body, v.size);
        }
    }
    if (!rc) {
        c->reply.size = MB_TOKEN_SIZE + MB_RECIPIENT_SIZE + v.size;
        c->put = u_malloc(c->reply.size);
        if (!c->put) rc = SQLITE_NOMEM;
        else {
            memcpy(c->put, c->input + MB_STORED_SIZE, MB_TOKEN_SIZE);
            memcpy(c->put + MB_TOKEN_SIZE, c->input + MB_STORED_RECIPIENT_OFF, 32);
            memcpy(c->put + MB_TOKEN_SIZE + MB_RECIPIENT_SIZE, body, v.size);
        }
    }
    int final = sqlite3_finalize(st); if (rc || final) return rc ? rc : final;
    st = NULL;
    rc = mail_position(db, &st,
        "INSERT INTO dm_mail_assignments(sender,recipient,seq,node,conv_id,body_hash,grouped,token,retry_at)"
        " SELECT ?1,?2,?3,?4,?5,?6,?7,?8,?9 WHERE"
        " EXISTS(SELECT 1 FROM dm_mail_assignments WHERE sender=?1 AND recipient=?2 AND seq=?3 AND node=?4)"
        " OR ((SELECT count(*) FROM dm_mail_assignments WHERE sender=?1 AND recipient=?2 AND seq=?3)<2"
        " AND (SELECT count(*) FROM dm_mail_assignments)<?10"
        " AND (SELECT count(*) FROM dm_mail_assignments WHERE node=?4)<(?10+3)/4)"
        " ON CONFLICT(sender,recipient,seq,node) DO UPDATE SET token=excluded.token,retry_at=excluded.retry_at,stored=0"
        " WHERE body_hash=excluded.body_hash AND conv_id=excluded.conv_id AND receipt IS NULL", c->self, c->input);
    if (!rc) rc = sqlite3_bind_blob(st, 4, c->peer, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 5, conv, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 6, hash, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(st, 7, v.mode == DM_MODE_GROUPS);
    if (!rc) rc = sqlite3_bind_blob(st, 8, c->input + MB_STORED_SIZE, MB_TOKEN_SIZE, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 9, c->now + 20);
    if (!rc) rc = sqlite3_bind_int64(st, 10, c->max_jobs);
    if (!rc) rc = sqlite3_step(st);
    final = sqlite3_finalize(st);
    if (rc != SQLITE_DONE || final) return rc == SQLITE_DONE ? final : rc;
    if (!sqlite3_changes(db)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM placement deferred: open assignment limit conv=%s seq=%llu", conv, (unsigned long long)v.seq);
        return SQLITE_OK;
    }
    c->reply.cmd = MB_PUT;
    return SQLITE_OK;
}

/* CLOSED завершает только подтверждённую доставку. EMPTY и FULL относятся к одной конкретной попытке. */
int dm_mail_control_write(sqlite3* db, struct dm_mail_control* c) {
    if (!db || !c || sqlite3_get_autocommit(db) || c->now < 0 || c->now > INT64_MAX - 20) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM control requires active WRITE and valid clock"); return SQLITE_MISUSE;
    }
    memcpy(c->reply.node, c->peer, 32);
    if (c->cmd == MB_FINAL) return mail_final(db, c);
    uint64_t number, seq; memcpy(&number, c->input, 8); memcpy(&seq, c->input + 8, 8);
    char conv[21]; snprintf(conv, sizeof(conv), "%llu", (unsigned long long)number);
    int rc = SQLITE_AUTH;
    if (!number || number > INT64_MAX || !seq || seq > INT64_MAX || !dm_wire_node_id(c->input + MB_STORED_RECIPIENT_OFF)) goto done;
    if (c->cmd == MB_OFFER || c->cmd == MB_CHECK || c->cmd == MB_PUT) rc = mail_probe(db, c);
    else if (c->cmd == MB_GRANT) rc = mail_reserve(db, c, conv);
    else if (c->cmd == MB_FULL || c->cmd == MB_EMPTY || c->cmd == MB_CLOSED || c->cmd == MB_STORED) {
        sqlite3_stmt* st = NULL;
        int stored = c->cmd == MB_STORED;
        rc = mail_position(db, &st, stored ?
            "UPDATE dm_mail_assignments SET stored=1 WHERE sender=?1 AND recipient=?2 AND seq=?3 AND node=?4"
            " AND conv_id=?5 AND body_hash=?6 AND receipt IS NULL" :
            "DELETE FROM dm_mail_assignments WHERE sender=?1 AND recipient=?2 AND seq=?3 AND node=?4 AND conv_id=?5 AND body_hash=?6"
            " AND ((?7=1 AND receipt IS NOT NULL) OR (?7=0 AND token=?8))", c->self, c->input);
        if (!rc) rc = sqlite3_bind_blob(st, 4, c->peer, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_text(st, 5, conv, -1, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(st, 6, c->input + MB_STORED_HASH_OFF, 32, SQLITE_STATIC);
        if (!rc && !stored) rc = sqlite3_bind_int(st, 7, c->cmd == MB_CLOSED);
        if (!rc && !stored) rc = sqlite3_bind_blob(st, 8, c->input + MB_STORED_SIZE, MB_TOKEN_SIZE, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(st);
        int final = sqlite3_finalize(st); if (rc == SQLITE_DONE) rc = final;
        if (!rc) {
            c->released = !stored && sqlite3_changes(db);
            DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM placement result cmd=%u seq=%llu changed=%d", c->cmd, (unsigned long long)seq, sqlite3_changes(db));
        }
    }
done:
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_DM, "DM control cmd=%u conv=%s seq=%llu rc=%d: %s", c->cmd, conv, (unsigned long long)seq,
        rc, sqlite3_errcode(db) == rc ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    return rc;
}

/* Квитанции S и назначения A имеют независимые лимиты пачки. RETURNING отдаёт строки только worker. */
static int mail_retries(sqlite3* db, struct dm_mail_batch* batch, int author) {
    const char* sql = author ?
        "UPDATE dm_mail_assignments SET retry_at=?2 WHERE rowid IN (SELECT rowid FROM dm_mail_assignments"
        " WHERE retry_at<=?1 ORDER BY retry_at,rowid LIMIT ?3) RETURNING node,receipt,conv_id,seq,recipient,body_hash,token" :
        "UPDATE dm_mail_receipts SET retry_at=?2 WHERE rowid IN (SELECT rowid FROM dm_mail_receipts"
        " WHERE retry_at<=?1 ORDER BY retry_at,rowid LIMIT ?3) RETURNING sender,receipt";
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_int64(st, 1, batch->now);
    if (!rc) rc = sqlite3_bind_int64(st, 2, batch->now + (author ? 20 : 10));
    if (!rc) rc = sqlite3_bind_int(st, 3, DM_MAIL_BATCH_MAX);
    while (!rc && (rc = sqlite3_step(st)) == SQLITE_ROW) {
        rc = SQLITE_CORRUPT;
        const void* node = sqlite3_column_blob(st, 0);
        if (!node || sqlite3_column_bytes(st, 0) != 32 || batch->replies >= 2 * DM_MAIL_BATCH_MAX) break;
        struct dm_mail_reply* r = &batch->reply[batch->replies];
        memcpy(r->node, node, 32);
        if (author && sqlite3_column_type(st, 1) == SQLITE_NULL) {
            uint64_t conv = (uint64_t)sqlite3_column_int64(st, 2), seq = (uint64_t)sqlite3_column_int64(st, 3);
            const void *target = sqlite3_column_blob(st, 4), *hash = sqlite3_column_blob(st, 5), *token = sqlite3_column_blob(st, 6);
            if (!conv || !seq || !target || !hash || !token || sqlite3_column_bytes(st, 4) != 32 ||
                sqlite3_column_bytes(st, 5) != 32 || sqlite3_column_bytes(st, 6) != MB_TOKEN_SIZE) break;
            r->cmd = MB_CHECK; r->size = MB_TICKET_SIZE;
            memcpy(r->data, &conv, 8); memcpy(r->data + 8, &seq, 8);
            memcpy(r->data + MB_STORED_RECIPIENT_OFF, target, 32); memcpy(r->data + MB_STORED_HASH_OFF, hash, 32);
            memcpy(r->data + MB_STORED_SIZE, token, MB_TOKEN_SIZE);
        } else {
            const void* receipt = sqlite3_column_blob(st, 1);
            if (!receipt || sqlite3_column_bytes(st, 1) != DM_RECEIPT_SIZE) break;
            r->cmd = author ? MB_FINAL : MB_RECEIPT; r->size = DM_RECEIPT_SIZE;
            memcpy(r->data, receipt, r->size);
        }
        batch->replies++; rc = SQLITE_OK;
    }
    int final = sqlite3_finalize(st); if (rc == SQLITE_DONE) rc = final;
    if (rc) DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox retry claim author=%d rc=%d: %s", author, rc, sqlite3_errmsg(db));
    return rc;
}

/* Тела выделены worker, но после завершения доступны только caller/cleanup в uasync. */
void dm_mail_batch_clear(struct dm_mail_batch* batch) {
    if (!batch) return;
    for (unsigned i = 0; i < batch->count; i++) u_free(batch->items[i].body);
    memset(batch->items, 0, sizeof(batch->items)); batch->count = 0; batch->replies = 0;
}

/* Выбор и перенос retry_at атомарны; сеть не вызывается до закрытия транзакции caller. */
int dm_mail_batch_claim(sqlite3* db, struct dm_mail_batch* batch) {
    if (!db || !batch || batch->count || batch->replies || batch->now < 0 || batch->now > INT64_MAX - 20 || sqlite3_get_autocommit(db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox claim: invalid database/empty batch/time or no WRITE transaction");
        return SQLITE_MISUSE;
    }
    sqlite3_stmt* st = NULL; const char* stage = "select prepare";
    int rc = sqlite3_prepare_v2(db, "SELECT recipient,sender,seq,msg FROM dm_pending_messages"
        " WHERE retry_at<=? ORDER BY retry_at,seq,recipient,sender LIMIT ?", -1, &st, NULL);
    if (rc != SQLITE_OK) goto error;
    stage = "select bind"; rc = sqlite3_bind_int64(st, 1, batch->now); if (rc != SQLITE_OK) goto error;
    rc = sqlite3_bind_int64(st, 2, DM_MAIL_BATCH_MAX); if (rc != SQLITE_OK) goto error;
    for (;;) {
        stage = "select step"; rc = sqlite3_step(st); if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) goto error;
        stage = "pending type/size"; rc = SQLITE_CORRUPT;
        if (batch->count >= DM_MAIL_BATCH_MAX || sqlite3_column_type(st, 0) != SQLITE_BLOB || sqlite3_column_bytes(st, 0) != 32 ||
            sqlite3_column_type(st, 1) != SQLITE_BLOB || sqlite3_column_bytes(st, 1) != 32 || sqlite3_column_type(st, 2) != SQLITE_INTEGER ||
            sqlite3_column_type(st, 3) != SQLITE_BLOB || sqlite3_column_bytes(st, 3) <= 0 ||
            sqlite3_column_bytes(st, 3) > DM_BODY_MAX) goto error;
        struct dm_mail_delivery* item = &batch->items[batch->count];
        const void* recipient = sqlite3_column_blob(st, 0), *author = sqlite3_column_blob(st, 1);
        if (!recipient || !author) { rc = SQLITE_NOMEM; goto error; }
        memcpy(item->recipient, recipient, 32); memcpy(item->author, author, 32);
        sqlite3_int64 seq = sqlite3_column_int64(st, 2);
        if (seq <= 0) goto error;
        item->seq = (uint64_t)seq; item->size = (size_t)sqlite3_column_bytes(st, 3);
        const void* body = sqlite3_column_blob(st, 3); stage = "body copy"; rc = SQLITE_NOMEM;
        if (!body || !(item->body = u_malloc(item->size))) goto error;
        memcpy(item->body, body, item->size); batch->count++;
    }
    stage = "select finalize"; rc = sqlite3_finalize(st); st = NULL; if (rc != SQLITE_OK) goto error;
    stage = "retry controls";
    rc = mail_retries(db, batch, 0); if (!rc) rc = mail_retries(db, batch, 1);
    if (rc) goto error;
    if (!batch->count) return SQLITE_OK;
    stage = "update prepare";
    rc = sqlite3_prepare_v2(db, "UPDATE dm_pending_messages SET retry_at=? WHERE recipient=? AND sender=? AND seq=?", -1, &st, NULL);
    if (rc != SQLITE_OK) goto error;
    for (unsigned i = 0; i < batch->count; i++) {
        const struct dm_mail_delivery* item = &batch->items[i]; stage = "update bind";
        rc = sqlite3_bind_int64(st, 1, batch->now + 5); if (rc != SQLITE_OK) goto error;
        rc = sqlite3_bind_blob(st, 2, item->recipient, 32, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
        rc = sqlite3_bind_blob(st, 3, item->author, 32, SQLITE_STATIC); if (rc != SQLITE_OK) goto error;
        rc = sqlite3_bind_int64(st, 4, (sqlite3_int64)item->seq); if (rc != SQLITE_OK) goto error;
        stage = "update step"; rc = sqlite3_step(st); if (rc != SQLITE_DONE) goto error;
        if (sqlite3_changes(db) != 1) { stage = "pending disappeared inside WRITE"; rc = SQLITE_CORRUPT; goto error; }
        stage = "update reset"; rc = sqlite3_reset(st); if (rc != SQLITE_OK) goto error;
    }
    stage = "update finalize"; rc = sqlite3_finalize(st); st = NULL; if (rc != SQLITE_OK) goto error;
    return SQLITE_OK;
error:
    DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox claim: now=%lld count=%u stage=%s rc=%d: %s",
        (long long)batch->now, batch->count, stage, rc,
        (sqlite3_errcode(db) & 255) == (rc & 255) ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    int final = sqlite3_finalize(st);
    if (final != SQLITE_OK) DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox claim cleanup finalize rc=%d", final);
    dm_mail_batch_clear(batch); return rc;
}
