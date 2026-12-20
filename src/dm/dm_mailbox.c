/*
 * dm_mailbox.c — durable очередь суперузла. Сообщения и квитанции непрозрачны;
 * приём/удаление атомарны, роли и область маршрута проверяются на каждом PUT.
 */
#include "dm_mailbox.h"
#include "dm_core.h"
#include "dm_mailbox_media.h"
#include "dm_media_priv.h"
#include "dm_schema.h"
#include "dm_mailbox_store.h"
#include "dm_store.h"
#include "../utun_instance.h"
#include "../ntp_time.h"
#include "../chat/group_policy.h"
#include "../routing_layer/etcp_router.h"
#include "../routing_layer/topo_group.h"
#include "../transport_layer/etcp.h"
#include "../../lib/mem.h"
#include "../../lib/ll_queue.h"
#include "../../lib/debug_config.h"
#include "../../lib/db_async.h"
#include "../../lib/db_sql.h"
#include <sqlite3.h>
#include <string.h>
#include <stdio.h>
#include <openssl/sha.h>
#include <openssl/rand.h>

#define MB_ID "dm_mailbox"
#define MB_INFLIGHT 128
#define MB_BYTES (1024u * 1024u)
#define MB_PERMITS 256
_Static_assert(DM_BODY_MAX + MB_TOKEN_SIZE + MB_RECIPIENT_SIZE + 1 <= ROUTER_SIGNED_ENCRYPTED_LIMIT, "DM PUT too large");

/* Выдача и отзыв выполняются исключительно в uasync. После restart действующих разрешений нет. */
struct mb_permit {
    uint8_t peer[32], ticket[MB_TICKET_SIZE];
    uint64_t until;
};

struct dm_mb_state {
    struct UTUN_INSTANCE* inst;
    sqlite3* db;
    void* timer;
    struct dm_mb_media* media;
    struct mb_receipt_job* receipts; /* Незавершённые WRITE: destroy обнуляет их слабого владельца. */
    struct mb_delivery_job* delivery; /* Не больше одной пачки, включая ожидающую в DB-очереди. */
    struct mb_put_job* puts;       /* Незавершённые handle: stop отсоединяет владельца и запрашивает rollback. */
    struct mb_outgoing_job* outgoing; /* Проверка исходящих PUT/MEDIA_REQUEST, только слабые ссылки uasync. */
    struct mb_receive_job* incoming; /* Доставленные endpoint-сообщения до commit/отказа dm_receive_submit. */
    struct mb_control_job* controls;
    struct mb_permit offered[MB_PERMITS], granted[MB_PERMITS];
    struct { uint8_t peer[32]; uint64_t until; int media; } cooldown[16];
    unsigned cooldown_next, pending, control_count;
    size_t pending_bytes;
};

struct mb_control_job {
    struct dm_mail_control sql;
    struct dm_mb_state* owner;
    struct mb_control_job* next;
    struct UTUN_INSTANCE* inst;
    uint64_t group;
};

struct mb_receive_job {
    struct dm_mb_state* owner;   /* Destroy обнуляет перед освобождением mailbox. */
    struct mb_receive_job* next;
    struct UTUN_INSTANCE* inst; /* Живёт до completion dm_receive_submit. */
    uint64_t group;             /* Группа входного DELIVER; допуск суперузла проверяется заново. */
    uint8_t source_ed[32];      /* Точный обратный адрес доставки. */
};

struct mb_outgoing_sql {
    uint8_t node[32]; /* Первое открытое назначение, если есть. */
    int assigned, stored;
    uint64_t recipient;
    uint8_t self[32];    /* Замороженные источник и конкретный адресат. */
    uint8_t recipient_ed[32];  /* Точный адресат исходящего пакета. */
    const uint8_t* body;        /* Собственная копия в конце job, не runtime. */
    size_t size;
    int media;                 /* 0=PUT из outbox,1=MEDIA_REQUEST из dm_files. */
};
struct mb_outgoing_job {
    struct mb_outgoing_sql sql;
    struct dm_mb_state* owner;  /* Destroy обнуляет перед освобождением mailbox. */
    struct UTUN_INSTANCE* inst; /* Ядро живёт до DB drain. */
    struct mb_outgoing_job* next;
    uint8_t body[];
};

struct mb_receipt_sql {
    uint8_t receipt[DM_RECEIPT_SIZE]; /* Собственная копия входящего ACK; никаких runtime-указателей. */
    struct dm_mail_receipt_update update; /* Подготовленный SQL-результат; отправка только после commit. */
};
struct mb_receipt_job {
    struct mb_receipt_sql sql;
    struct dm_mb_state* owner;     /* Слабая ссылка, используется только в uasync. */
    struct mb_receipt_job* next;
    struct UTUN_INSTANCE* inst;    /* Ядро живёт до DB drain. */
    uint64_t group;                /* Предпочтительная область ответа; маршрут проверяется повторно. */
};
struct mb_delivery_job {
    struct dm_mail_batch batch;    /* Worker видит только время и собственные копии сообщений. */
    struct dm_mb_state* owner;     /* Только uasync; destroy отсоединяет до освобождения mailbox. */
    struct UTUN_INSTANCE* inst;    /* Ядро живёт до DB drain. */
};
struct mb_put_sql {
    struct dm_mail_limits limits;
    uint8_t token[MB_TOKEN_SIZE];
    uint64_t recipient;          /* Локальный ключ строки очереди. */
    uint8_t recipient_ed[32];    /* Адресат из подписанной кодограммы. */
    const uint8_t* body;          /* Собственная копия в конце job, живёт до итогового callback. */
    size_t size;
    uint8_t receipt[DM_RECEIPT_SIZE]; /* Копия tombstone для проверки в worker. */
};
struct mb_put_job {
    struct mb_put_sql sql;        /* Worker использует только эту часть. */
    struct dm_mb_state* owner;    /* Слабая ссылка, только uasync. */
    struct mb_put_job* next;
    struct UTUN_INSTANCE* inst;   /* Живёт до DB drain. */
    struct db_async_tx* tx;       /* Принадлежит движку до итогового callback. */
    uint64_t group, author, seq;  /* Область запроса и локальный номер автора для диагностики. */
    uint8_t author_ed[32];       /* Подписанный автор из сообщения. */
    int media_only, reply;        /* MEDIA_REQUEST не отвечает; PUT возвращает STORED либо RECEIPT после commit. */
    uint8_t body[];
};

struct dm_mb_media* dm_mailbox_get_media(struct UTUN_INSTANCE* inst) {
    return inst && inst->dm_mailbox ? inst->dm_mailbox->media : NULL;
}

/* Подписать контроль и передать владение пакетом router, учитывая backpressure. */
static int mb_send(struct dm_mb_state* mb, uint64_t gid, const uint8_t ed[32], uint8_t cmd, const uint8_t* body, size_t len) {
    char peer[65]; sc_public_key_hex(ed, peer);
    if (mb->inst->destroying || !mb->inst->chat_content_started) {
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM mailbox send stopped peer=%s cmd=%u", peer, cmd); return -1;
    }
    if (!dm_route_group_key(mb->inst, ed, gid, &gid, ETCP_RT_ID_DM_MAILBOX)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "%s: no admitted route peer=%s cmd=%u", MB_ID, peer, cmd); return -1;
    }
    struct ETCP_ROUTER_CONN* route = etcp_router_conn_get_key(mb->inst, gid, ed, ETCP_RT_ID_DM_MAILBOX);
    if (!route) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: router channel allocation failed peer=%s", MB_ID, peer);
        return -1;
    }
    if (!etcp_router_conn_send_q_has_room(route)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "%s: backpressure peer=%s", MB_ID, peer);
        return -1;
    }
    struct ll_entry* e = queue_entry_new(0);
    if (!e) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: packet allocation failed", MB_ID); return -1; }
    e->dgram = u_malloc(len + 2);
    if (!e->dgram) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: payload allocation failed", MB_ID);
        queue_entry_free(e);
        return -1;
    }
    e->dgram[0] = ETCP_RT_ID_DM_MAILBOX;
    e->dgram[1] = cmd;
    memcpy(e->dgram + 2, body, len);
    e->len = (uint16_t)(len + 2);
    int rc = etcp_route_send_key(mb->inst, gid, ed, e, 1, ROUTER_FLAG_SIGNED);
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: route failed peer=%s group=%llu cmd=%u rc=%d", MB_ID,
                       peer, (unsigned long long)gid, cmd, rc);
    return rc;
}

/* Проверять каждый SQL результат, в том числе границы транзакций. */
static int mb_exec(struct dm_mb_state* mb, const char* sql) {
    int rc = sqlite3_exec(mb->db, sql, NULL, NULL, NULL);
    if (rc != SQLITE_OK) DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: SQL rc=%d error=%s statement=%s",
                                    MB_ID, rc, sqlite3_errmsg(mb->db), sql);
    return rc == SQLITE_OK ? 0 : -1;
}

/* Допуск проверяется в loop перед каждым продолжением; worker не читает группу/owner. */
static int mb_put_current(void* arg) {
    struct mb_put_job* job = arg;
    return !job->inst->destroying && job->inst->chat_content_started && job->owner && job->inst->dm_mailbox == job->owner &&
        topo_group_chat_key_allowed(job->inst, job->group, job->author_ed) && dm_peer_role_key(job->inst, job->inst->my_ed25519_pubkey, "supernode");
}
static void mb_put_detach(struct mb_put_job* job) {
    if (!job->owner) return;
    struct mb_put_job** slot = &job->owner->puts;
    while (*slot && *slot != job) slot = &(*slot)->next;
    if (*slot) {
        *slot = job->next;
        job->owner->pending--; job->owner->pending_bytes -= job->sql.size;
    }
    else DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox PUT cleanup lost owner=%p", (void*)job->owner);
    job->owner = NULL;
}
/* FULL привязан к конкретной выдаче GRANT. Повторный отказ не удалит более новое назначение. */
static void mb_full(struct dm_mb_state* mb, uint64_t group, const uint8_t* author, const struct mb_put_sql* sql, int media) {
    uint8_t ticket[MB_TICKET_SIZE];
    memcpy(ticket, sql->body, 16); memcpy(ticket + MB_STORED_RECIPIENT_OFF, sql->recipient_ed, 32);
    SHA256(sql->body, sql->size, ticket + MB_STORED_HASH_OFF);
    memcpy(ticket + MB_STORED_SIZE, sql->token, MB_TOKEN_SIZE);
    if (media) mb_send(mb, group, author, MB_MEDIA_FULL, ticket, MB_STORED_SIZE);
    else mb_send(mb, group, author, MB_FULL, ticket, sizeof(ticket));
}
/* Ответ подтверждает committed запись. После mb_send owner может быть уничтожен, job уже отсоединён. */
static void mb_put_finished(void* arg, const struct db_async_result* result) {
    struct mb_put_job* job = arg; job->tx = NULL; int current = mb_put_current(job);
    struct dm_mb_state* owner = job->owner; mb_put_detach(job);
    if (current && job->sql.limits.full && result->status) {
        mb_full(owner, job->group, job->author_ed, &job->sql, job->media_only);
    } else if (result->status || !current) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox PUT complete author=%016llx seq=%llu status=%d sqlite=%d current=%d: %s",
            (unsigned long long)job->author, (unsigned long long)job->seq, result->status, result->sqlite_code, current,
            result->message[0] ? result->message : "mailbox stopped or access changed");
    } else {
        DEBUG_INFO(DEBUG_CATEGORY_DM, "DM mailbox PUT committed author=%016llx recipient=%016llx seq=%llu media=%d reply=%d",
            (unsigned long long)job->author, (unsigned long long)job->sql.recipient, (unsigned long long)job->seq,
            job->media_only, job->reply);
        if (job->reply == MB_RECEIPT) mb_send(owner, job->group, job->author_ed, MB_RECEIPT, job->sql.receipt, DM_RECEIPT_SIZE);
        else if (job->reply == MB_STORED) {
            uint8_t stored[MB_STORED_SIZE]; memcpy(stored, job->sql.body, 16);
            memcpy(stored + MB_STORED_RECIPIENT_OFF, job->sql.recipient_ed, MB_RECIPIENT_SIZE);
            SHA256(job->sql.body, job->sql.size, stored + MB_STORED_HASH_OFF); mb_send(owner, job->group, job->author_ed, MB_STORED, stored, sizeof(stored));
        }
    }
    u_free(job);
}
static void mb_put_reject(struct mb_put_job* job, int code, const char* reason) {
    struct db_async_result result = {.status=DB_ASYNC_SQL, .sqlite_code=code};
    snprintf(result.message, sizeof(result.message), "%s", reason);
    DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox PUT rejected author=%016llx recipient=%016llx seq=%llu sqlite=%d: %s",
        (unsigned long long)job->author, (unsigned long long)job->sql.recipient, (unsigned long long)job->seq, code, reason);
    db_tx_abort(job->tx, &result);
}
static int mb_put_continue(struct mb_put_job* job, int status) {
    if (status) return 0; /* Движок уже завершает handle с rollback. */
    if (mb_put_current(job)) return 1;
    DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox PUT continuation cancelled author=%016llx seq=%llu",
        (unsigned long long)job->author, (unsigned long long)job->seq);
    db_tx_abort(job->tx, NULL); return 0;
}
static int mb_put_verify(sqlite3* db, void* arg) {
    struct mb_put_sql* sql = arg; return dm_store_verify_message_for(db, sql->recipient, sql->recipient_ed, sql->body, sql->size);
}
static int mb_put_verify_receipt(sqlite3* db, void* arg) {
    struct mb_put_sql* sql = arg; return dm_store_verify_receipt(db, sql->receipt, sql->body, sql->size);
}
static int mb_put_register_media(sqlite3* db, void* arg) {
    struct mb_put_sql* sql = arg;
    sqlite3_int64 before = sqlite3_total_changes64(db);
    int rc = dm_mailbox_media_register(db, sql->recipient_ed, sql->body, sql->size);
    if (rc || before == sqlite3_total_changes64(db)) return rc;
    return dm_mail_quota(db, &sql->limits, sql->body + DM_MSG_AUTHOR_OFF, sql->recipient_ed);
}
static void mb_put_commit(void* arg, const struct db_async_result* result) {
    struct mb_put_job* job = arg; if (mb_put_continue(job, result->status)) db_tx_commit(job->tx);
}
/* При повторе той же позиции сохраняется первое точное тело; другая подписанная версия не подменяет его. */
static void mb_put_exact(void* arg, const struct db_sql_result* result) {
    struct mb_put_job* job = arg; if (!mb_put_continue(job, result->outcome.status)) return;
    if (result->rows != 1 || result->columns != 1 || result->values[0].type != SQLITE_BLOB ||
        result->values[0].bytes != job->sql.size || memcmp(result->values[0].data, job->sql.body, job->sql.size)) {
        mb_put_reject(job, SQLITE_AUTH, "conflicting pending body"); return;
    }
    job->reply = MB_STORED; db_tx_commit(job->tx);
}
static void mb_put_lookup(struct mb_put_job* job) {
    db_tx_query(job->tx, "SELECT msg FROM dm_pending_messages WHERE recipient=? AND sender=? AND seq=?",
        DB_ARGS(DB_BLOB(job->sql.recipient_ed, 32), DB_BLOB(job->author_ed, 32), DB_I64(job->seq)), mb_put_exact, job);
}
static int mb_quota_work(sqlite3* db, void* arg) {
    struct mb_put_sql* sql = arg;
    return dm_mail_quota(db, &sql->limits, sql->body + DM_MSG_AUTHOR_OFF, sql->recipient_ed);
}
static void mb_quota_checked(void* arg, const struct db_async_result* result) {
    struct mb_put_job* job = arg;
    if (mb_put_continue(job, result->status)) mb_put_lookup(job);
}
/* При дубле места уже заняты. Даже после снижения квоты проверяем и подтверждаем исходное тело. */
static void mb_put_inserted(void* arg, const struct db_sql_result* result) {
    struct mb_put_job* job = arg; if (!mb_put_continue(job, result->outcome.status)) return;
    if (!result->changes) { mb_put_lookup(job); return; }
    db_tx_run(job->tx, &(struct db_async_task){.name="mailbox-quota", .work=mb_quota_work, .data=&job->sql,
        .done=mb_quota_checked, .guard=mb_put_current});
}
/* Tombstone не восстанавливает pending: копируем и проверяем квитанцию, иначе сохраняем неизменяемое тело. */
static void mb_put_tombstone(void* arg, const struct db_sql_result* result) {
    struct mb_put_job* job = arg; if (!mb_put_continue(job, result->outcome.status)) return;
    if (!result->rows) {
        db_tx_exec(job->tx, "INSERT INTO dm_pending_messages(recipient,sender,seq,msg,retry_at) VALUES(?,?,?,?,0)"
            " ON CONFLICT(recipient,sender,seq) DO NOTHING", DB_ARGS(DB_BLOB(job->sql.recipient_ed, 32), DB_BLOB(job->author_ed, 32),
            DB_I64(job->seq), DB_BLOB(job->sql.body, job->sql.size)), mb_put_inserted, job); return;
    }
    if (result->rows != 1 || result->columns != 1 || result->values[0].type != SQLITE_BLOB ||
        result->values[0].bytes != DM_RECEIPT_SIZE) { mb_put_reject(job, SQLITE_MISMATCH, "invalid stored receipt type/size"); return; }
    memcpy(job->sql.receipt, result->values[0].data, DM_RECEIPT_SIZE); job->reply = MB_RECEIPT;
    db_tx_run(job->tx, &(struct db_async_task){.name="mailbox-put-receipt", .work=mb_put_verify_receipt, .data=&job->sql,
        .done=mb_put_commit, .guard=mb_put_current});
}
/* После проверки подписи выбираем SQL-ветку; обе завершаются тем же handle и одним итоговым ответом. */
static void mb_put_verified(void* arg, const struct db_async_result* result) {
    struct mb_put_job* job = arg; if (!mb_put_continue(job, result->status)) return;
    if (job->media_only) {
        db_tx_run(job->tx, &(struct db_async_task){.name="mailbox-put-media", .work=mb_put_register_media, .data=&job->sql,
            .done=mb_put_commit, .guard=mb_put_current}); return;
    }
    db_tx_query(job->tx, "SELECT receipt FROM dm_mail_receipts WHERE recipient=? AND sender=? AND seq=?",
        DB_ARGS(DB_BLOB(job->sql.recipient_ed, 32), DB_BLOB(job->author_ed, 32), DB_I64(job->seq)), mb_put_tombstone, job);
}
static void mb_put_ready(void* arg, const struct db_async_result* result) {
    struct mb_put_job* job = arg; if (!mb_put_continue(job, result->status)) return;
    db_tx_run(job->tx, &(struct db_async_task){.name="mailbox-put-verify", .work=mb_put_verify, .data=&job->sql,
        .done=mb_put_verified, .guard=mb_put_current});
}

/* Вход копируется до освобождения пакета; SQL/crypto идут в handle, допуск и ответ остаются в uasync. */
static void mb_put_async(struct dm_mb_state* mb, uint64_t gid, uint64_t source, const uint8_t source_ed[32],
                         const uint8_t* p, size_t len, int media_only, const uint8_t* token) {
    struct dm_message_view view;
    if (!p || len < MB_RECIPIENT_SIZE || len - MB_RECIPIENT_SIZE > DM_BODY_MAX ||
        dm_message_parse(p + MB_RECIPIENT_SIZE, len - MB_RECIPIENT_SIZE, &view) || view.size != len - MB_RECIPIENT_SIZE ||
        (media_only && !view.media)) { DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox PUT invalid packet bytes=%zu media=%d", len, media_only); return; }
    uint64_t recipient = dm_wire_node_id(p);
    if (!recipient || source != view.author || memcmp(source_ed, view.author_ed, 32) || mb->inst->destroying || !mb->inst->chat_content_started || mb->inst->dm_mailbox != mb ||
        !topo_group_chat_key_allowed(mb->inst, gid, source_ed) || !dm_peer_role_key(mb->inst, mb->inst->my_ed25519_pubkey, "supernode")) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox PUT denied source=%016llx group=%016llx", (unsigned long long)source,
            (unsigned long long)gid); return;
    }
    size_t body_size = len - MB_RECIPIENT_SIZE;
    if (mb->pending >= MB_INFLIGHT || body_size > MB_BYTES - mb->pending_bytes) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM PUT worker queue busy pending=%u bytes=%zu", mb->pending, mb->pending_bytes); return;
    }
    struct mb_put_job* job = u_calloc(1, sizeof(*job) + body_size);
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox PUT job allocation failed bytes=%zu", len); return; }
    memcpy(job->sql.recipient_ed, p, MB_RECIPIENT_SIZE);
    memcpy(job->body, p + MB_RECIPIENT_SIZE, body_size); job->sql.body = job->body; job->sql.size = body_size; job->sql.recipient = recipient;
    memcpy(job->author_ed, view.author_ed, 32);
    job->owner = mb; job->inst = mb->inst; job->group = gid; job->author = view.author; job->seq = view.seq; job->media_only = media_only;
    job->sql.limits = dm_mail_limits_read(mb->inst);
    if (token) memcpy(job->sql.token, token, MB_TOKEN_SIZE);
    job->next = mb->puts; mb->puts = job; mb->pending++; mb->pending_bytes += body_size;
    job->tx = db_tx_begin(mb->inst->db_worker, "mailbox-put", DB_ASYNC_WRITE, mb_put_ready, mb_put_finished, job);
    if (!job->tx) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox PUT begin refused author=%016llx seq=%llu",
            (unsigned long long)job->author, (unsigned long long)job->seq); mb_put_detach(job); u_free(job);
    }
}

/* Принять неизменяемое тело; подтверждать только durable запись или точный повтор. */
static void mb_put_received(struct dm_mb_state* mb, uint64_t gid, uint64_t source, const uint8_t source_ed[32],
                            const uint8_t* p, size_t len, int media_only, const uint8_t* token) {
    if (db_async_can_write(mb->inst->db_worker)) { mb_put_async(mb, gid, source, source_ed, p, len, media_only, token); return; }
    if (!p || len < MB_RECIPIENT_SIZE || len - MB_RECIPIENT_SIZE > DM_BODY_MAX) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: invalid PUT bytes=%zu", MB_ID, len); return;
    }
    const uint8_t* recipient_ed = p;
    uint64_t recipient = dm_wire_node_id(recipient_ed), author, seq;
    p += MB_RECIPIENT_SIZE;
    len -= MB_RECIPIENT_SIZE;
    struct dm_message_view view;
    if (!recipient || dm_store_verify_message_for(mb->db, recipient, recipient_ed, p, len) || dm_message_parse(p, len, &view)) return;
    seq = view.seq; author = view.author;
    if (source != author || memcmp(source_ed, view.author_ed, 32) || !dm_peer_role_key(mb->inst, mb->inst->my_ed25519_pubkey, "supernode")) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: unauthorized PUT source=%llu recipient=%llu group=%llu", MB_ID,
                   (unsigned long long)source, (unsigned long long)recipient, (unsigned long long)gid);
        return;
    }
    sqlite3_stmt* st = NULL;
    struct mb_put_sql sql = {.body=p, .size=len, .limits=dm_mail_limits_read(mb->inst)};
    memcpy(sql.recipient_ed, recipient_ed, 32);
    if (token) memcpy(sql.token, token, MB_TOKEN_SIZE);
    if (mb_exec(mb, "BEGIN IMMEDIATE") != 0) return;
    if (media_only) {
        if (!dm_message_media(p, len) || mb_put_register_media(mb->db, &sql) || mb_exec(mb, "COMMIT")) {
            if (!mb_exec(mb, "ROLLBACK") && sql.limits.full) mb_full(mb, gid, source_ed, &sql, 1);
        } else DEBUG_INFO(DEBUG_CATEGORY_DM, "DM media request committed author=%016llx recipient=%016llx seq=%llu",
            (unsigned long long)author, (unsigned long long)recipient, (unsigned long long)seq);
        return;
    }
    int rc = sqlite3_prepare_v2(mb->db,
        "SELECT receipt FROM dm_mail_receipts WHERE recipient=? AND sender=? AND seq=?", -1, &st, NULL);
    if (rc != SQLITE_OK) goto fail;
    sqlite3_bind_blob(st, 1, recipient_ed, 32, SQLITE_STATIC);
    sqlite3_bind_blob(st, 2, view.author_ed, 32, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)seq);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        uint8_t receipt[DM_RECEIPT_SIZE];
        if (sqlite3_column_bytes(st, 0) != DM_RECEIPT_SIZE) goto fail;
        memcpy(receipt, sqlite3_column_blob(st, 0), sizeof(receipt));
        sqlite3_finalize(st);
        st = NULL;
        if (mb_exec(mb, "COMMIT") != 0) goto fail;
        if (dm_verify_receipt(mb->inst, receipt, p, len) == 0)
            mb_send(mb, gid, view.author_ed, MB_RECEIPT, receipt, sizeof(receipt));
        return; /* Поздний PUT не возрождает доставленную задачу. */
    }
    if (rc != SQLITE_DONE) goto fail;
    sqlite3_finalize(st);
    st = NULL;
    rc = sqlite3_prepare_v2(mb->db,
        "INSERT INTO dm_pending_messages(recipient,sender,seq,msg,retry_at) VALUES(?,?,?,?,0)"
        " ON CONFLICT(recipient,sender,seq) DO NOTHING", -1, &st, NULL);
    if (rc != SQLITE_OK) goto fail;
    sqlite3_bind_blob(st, 1, recipient_ed, 32, SQLITE_STATIC);
    sqlite3_bind_blob(st, 2, view.author_ed, 32, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)seq);
    sqlite3_bind_blob(st, 4, p, (int)len, SQLITE_STATIC);
    rc = sqlite3_step(st);
    if (rc != SQLITE_DONE) goto fail;
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_changes(mb->db)) {
        rc = mb_quota_work(mb->db, &sql);
        if (sql.limits.full) {
            if (!mb_exec(mb, "ROLLBACK")) mb_full(mb, gid, source_ed, &sql, 0);
            return;
        }
        if (rc) goto fail;
    }
    rc = sqlite3_prepare_v2(mb->db,
        "SELECT msg FROM dm_pending_messages WHERE recipient=? AND sender=? AND seq=?", -1, &st, NULL);
    if (rc != SQLITE_OK) goto fail;
    sqlite3_bind_blob(st, 1, recipient_ed, 32, SQLITE_STATIC);
    sqlite3_bind_blob(st, 2, view.author_ed, 32, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)seq);
    rc = sqlite3_step(st);
    if (rc != SQLITE_ROW || sqlite3_column_bytes(st, 0) != (int)len ||
        memcmp(sqlite3_column_blob(st, 0), p, len)) goto fail;
    sqlite3_finalize(st);
    st = NULL;
    if (mb_exec(mb, "COMMIT") != 0) goto fail;
    uint8_t stored[MB_STORED_SIZE]; memcpy(stored, p, 16);
    memcpy(stored + MB_STORED_RECIPIENT_OFF, recipient_ed, MB_RECIPIENT_SIZE); SHA256(p, len, stored + MB_STORED_HASH_OFF);
    mb_send(mb, gid, view.author_ed, MB_STORED, stored, sizeof(stored));
    DEBUG_INFO(DEBUG_CATEGORY_DM, "%s: stored sender=%llu recipient=%llu seq=%llu group=%llu", MB_ID,
               (unsigned long long)author, (unsigned long long)recipient, (unsigned long long)seq, (unsigned long long)gid);
    return;
fail:
    DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: PUT database/conflict rc=%d error=%s", MB_ID, rc, sqlite3_errmsg(mb->db));
    sqlite3_finalize(st);
    mb_exec(mb, "ROLLBACK");
}

/* Сначала durable квитанция, затем удаление точной копии в той же транзакции. */
static int mb_receipt_work(sqlite3* db, void* arg) {
    struct mb_receipt_sql* sql = arg; return dm_mail_receipt_apply(db, sql->receipt, &sql->update);
}
static int mb_receipt_current(void* arg) {
    struct mb_receipt_job* job = arg;
    return !job->inst->destroying && job->inst->chat_content_started && job->owner && job->inst->dm_mailbox == job->owner;
}
static void mb_receipt_cleanup(void* arg) {
    struct mb_receipt_job* job = arg;
    if (job->owner) {
        struct mb_receipt_job** slot = &job->owner->receipts;
        while (*slot && *slot != job) slot = &(*slot)->next;
        if (*slot) *slot = job->next;
        else DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox receipt cleanup lost owner=%p", (void*)job->owner);
    }
    u_free(job);
}
/* Ответ автору подтверждает уже committed tombstone, включая повтор без pending-копии. */
static void mb_receipt_done(void* arg, const struct db_async_result* result) {
    struct mb_receipt_job* job = arg; int current = mb_receipt_current(job);
    if (result->status || !current) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox receipt complete status=%d rc=%d current=%d: %s",
            result->status, result->sqlite_code, current,
            result->message[0] ? result->message : "mailbox stopped/replaced or core is being destroyed"); return;
    }
    const struct dm_mail_receipt_update* update = &job->sql.update;
    if (!update->known) return;
    if (update->removed) DEBUG_INFO(DEBUG_CATEGORY_DM, "DM mailbox delivery committed sender=%016llx recipient=%016llx seq=%llu",
        (unsigned long long)update->author, (unsigned long long)update->recipient, (unsigned long long)update->seq);
    mb_send(job->owner, job->group, job->sql.receipt + DM_FACT_AUTHOR_OFF, MB_RECEIPT, job->sql.receipt, DM_RECEIPT_SIZE);
}

/* Переходный единственный writer: та же SQL-работа до общего переключения backend на RW.
 * Workerless file не допускается, неудачный RW worker никогда не вызывает этот путь. */
static void mb_legacy_write(struct dm_mb_state* mb, db_async_work_fn work, void* data, struct db_async_result* result) {
    *result = (struct db_async_result){.status=DB_ASYNC_CLOSED, .sqlite_code=SQLITE_ABORT};
    snprintf(result->message, sizeof(result->message), "mailbox has no asynchronous writer");
    const char* file = mb->db ? sqlite3_db_filename(mb->db, "main") : NULL;
    if (!mb->db || db_async_can_write(mb->inst->db_worker) || (!mb->inst->db_worker && (!file || *file))) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox legacy WRITE unavailable"); return;
    }
    int started = 0, rc = sqlite3_exec(mb->db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
    if (rc == SQLITE_OK) { started = 1; rc = work(mb->db, data); }
    if (rc == SQLITE_OK) rc = sqlite3_exec(mb->db, "COMMIT", NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox legacy WRITE rc=%d: %s", rc,
            (sqlite3_errcode(mb->db) & 255) == (rc & 255) ? sqlite3_errmsg(mb->db) : sqlite3_errstr(rc));
        if (started && !sqlite3_get_autocommit(mb->db)) {
            int rollback = sqlite3_exec(mb->db, "ROLLBACK", NULL, NULL, NULL);
            if (rollback != SQLITE_OK) DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox rollback rc=%d: %s", rollback, sqlite3_errmsg(mb->db));
            if (!sqlite3_get_autocommit(mb->db)) {
                DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox transaction remains open; requesting owner stop");
                utun_instance_stop(mb->inst);
            }
        }
    }
    result->status = rc ? DB_ASYNC_SQL : DB_ASYNC_OK; result->sqlite_code = rc;
    snprintf(result->message, sizeof(result->message), "legacy mailbox WRITE: %s", sqlite3_errstr(rc));
}

/* Проверить область отправителя в loop; подпись, точное тело и изменение очереди проверяет SQL worker. */
static void mb_receipt_received(struct dm_mb_state* mb, uint64_t gid, uint64_t source, const uint8_t source_ed[32], const uint8_t* r) {
    uint64_t author = dm_wire_node_id(r + DM_FACT_AUTHOR_OFF), recipient = dm_wire_node_id(r + DM_FACT_RECIPIENT_OFF);
    if (!author || !recipient) return;
    if (!memcmp(r + DM_FACT_AUTHOR_OFF, mb->inst->my_ed25519_pubkey, 32)) { dm_receipt_submit(mb->inst, r, NULL, NULL); return; }
    if (memcmp(source_ed, r + DM_FACT_AUTHOR_OFF, 32) && memcmp(source_ed, r + DM_FACT_RECIPIENT_OFF, 32)) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: receipt outside authorized scope source=%llu group=%llu", MB_ID,
            (unsigned long long)source, (unsigned long long)gid); return;
    }
    if (mb->inst->destroying || !mb->inst->chat_content_started || mb->inst->dm_mailbox != mb) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox receipt after owner stop"); return;
    }
    struct mb_receipt_job* job = u_calloc(1, sizeof(*job));
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox receipt allocation failed group=%llu", (unsigned long long)gid); return; }
    memcpy(job->sql.receipt, r, DM_RECEIPT_SIZE); job->owner = mb; job->inst = mb->inst; job->group = gid;
    job->next = mb->receipts; mb->receipts = job;
    if (db_async_can_write(mb->inst->db_worker)) {
        db_async_run(mb->inst->db_worker, &(struct db_async_task){.name="mailbox-receipt", .mode=DB_ASYNC_WRITE,
            .work=mb_receipt_work, .data=&job->sql, .done=mb_receipt_done, .cleanup=mb_receipt_cleanup, .guard=mb_receipt_current}); return;
    }
    struct db_async_result result; mb_legacy_write(mb, mb_receipt_work, &job->sql, &result);
    mb_receipt_done(job, &result); mb_receipt_cleanup(job);
}

/* Суперузел должен сохранять роль и допуск до начала SQL и ответа на committed DELIVER. */
static int mb_receive_current(void* arg) {
    struct mb_receive_job* job = arg;
    return job->owner && !job->inst->destroying && job->inst->chat_content_started && job->inst->dm_mailbox == job->owner &&
        topo_group_chat_key_allowed(job->inst, job->group, job->source_ed) && dm_peer_role_key(job->inst, job->source_ed, "supernode");
}
static void mb_delivered(void* arg, const struct dm_receive_result* result) {
    struct mb_receive_job* job = arg;
    if (!result->status && mb_receive_current(job)) mb_send(job->owner, job->group, job->source_ed, MB_RECEIPT, result->receipt, DM_RECEIPT_SIZE);
    if (job->owner) {
        struct mb_receive_job** slot = &job->owner->incoming;
        while (*slot && *slot != job) slot = &(*slot)->next;
        if (*slot) *slot = job->next;
        else DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox DELIVER cleanup lost owner=%p", (void*)job->owner);
    }
    u_free(job);
}

/* Позиция включает полный хеш, отправителя, беседу и адресата. Гасим разрешение до отправки в SQL. */
static int mb_permit_take(struct mb_permit* list, const uint8_t peer[32], const uint8_t* fact, const uint8_t* token) {
    uint64_t now = get_time_us();
    for (unsigned i = 0; i < MB_PERMITS; i++) {
        struct mb_permit* p = &list[i];
        if (p->until <= now || memcmp(p->peer, peer, 32) || memcmp(p->ticket, fact, MB_STORED_SIZE)) continue;
        if (token && memcmp(p->ticket + MB_STORED_SIZE, token, MB_TOKEN_SIZE)) return 0;
        p->until = 0;
        return 1;
    }
    return 0;
}

/* Короткоживущее состояние. Повтор OFFER заменяет предыдущее разрешение того же узла. */
static int mb_permit_add(struct mb_permit* list, const uint8_t peer[32], const uint8_t* fact, const uint8_t* token) {
    mb_permit_take(list, peer, fact, NULL);
    uint64_t now = get_time_us();
    for (unsigned i = 0; i < MB_PERMITS; i++) {
        struct mb_permit* p = &list[i];
        if (p->until > now) continue;
        memcpy(p->peer, peer, 32); memcpy(p->ticket, fact, MB_STORED_SIZE);
        if (token) memcpy(p->ticket + MB_STORED_SIZE, token, MB_TOKEN_SIZE);
        p->until = now + 30000000;
        return 1;
    }
    DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox permission queue full limit=%u", MB_PERMITS);
    return 0;
}

static int mb_control_current(void* arg) {
    struct mb_control_job* job = arg;
    if (!job->owner || job->inst->destroying || !job->inst->chat_content_started || job->inst->dm_mailbox != job->owner ||
        !topo_group_chat_key_allowed(job->inst, job->group, job->sql.peer)) return 0;
    if (job->sql.cmd == MB_OFFER) return dm_peer_role_key(job->inst, job->inst->my_ed25519_pubkey, "supernode");
    if (job->sql.cmd == MB_GRANT || job->sql.cmd == MB_STORED) return dm_peer_role_key(job->inst, job->sql.peer, "supernode");
    return 1;
}

static void mb_control_cleanup(void* arg) {
    struct mb_control_job* job = arg;
    if (job->owner) {
        struct mb_control_job** slot = &job->owner->controls;
        while (*slot && *slot != job) slot = &(*slot)->next;
        if (*slot) { *slot = job->next; job->owner->control_count--; }
        else DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM control cleanup lost owner");
    }
    u_free(job->sql.put); u_free(job);
}

static int mb_control_work(sqlite3* db, void* arg) {
    struct mb_control_job* job = arg;
    return dm_mail_control_write(db, &job->sql);
}

/* Заполненный S пропускаем при следующем выборе. Обслуживание договорённых передач продолжается. */
static void mb_pause(struct dm_mb_state* mb, const uint8_t peer[32], int media) {
    unsigned i = mb->cooldown_next++ % 16;
    memcpy(mb->cooldown[i].peer, peer, 32); mb->cooldown[i].until = get_time_us() + 30000000; mb->cooldown[i].media = media;
    DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM mailbox FULL peer=%s media=%d retry in 30s", sc_public_key_hex(peer, (char[65]){0}), media);
}

/* GRANT и PUT выдаются после успешной сверки. FINAL/CLOSED не зависят от сохранения роли S. */
static void mb_control_done(void* arg, const struct db_async_result* result) {
    struct mb_control_job* job = arg;
    struct dm_mail_control* c = &job->sql;
    if (result->status || !mb_control_current(job)) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM control cancelled cmd=%u status=%d sqlite=%d: %s", c->cmd, result->status,
            result->sqlite_code, result->message); return;
    }
    struct dm_mb_state* mb = job->owner;
    struct dm_mail_reply* r = &c->reply;
    if (c->cmd == MB_FULL && c->released) mb_pause(mb, c->peer, 0);
    if (!r->cmd) return;
    if (r->cmd == MB_GRANT) {
        uint8_t* token = r->data + MB_STORED_SIZE;
        if (RAND_bytes(token, MB_TOKEN_SIZE) != 1) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM GRANT random token failed"); return; }
        if (!mb_permit_add(mb->granted, c->peer, r->data, token)) return;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM control committed cmd=%u reply=%u peer=%s bytes=%zu", c->cmd, r->cmd,
        sc_public_key_hex(c->peer, (char[65]){0}), r->size);
    mb_send(mb, job->group, r->node, r->cmd, r->cmd == MB_PUT ? c->put : r->data, r->size);
}

/* Один FIFO writer упорядочивает PUT, CHECK и FINAL, включая уже начавшиеся транзакции. */
static void mb_control(struct dm_mb_state* mb, uint64_t gid, const uint8_t source[32], uint8_t cmd, const uint8_t* p, size_t len) {
    if (mb->control_count >= MB_INFLIGHT + 16 || (mb->control_count >= MB_INFLIGHT && (cmd == MB_OFFER || cmd == MB_GRANT || cmd == MB_PUT))) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM control queue busy cmd=%u pending=%u", cmd, mb->control_count); return;
    }
    if (cmd == MB_GRANT && !mb_permit_take(mb->offered, source, p, NULL)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM GRANT ignored: no active offer"); return;
    }
    if (cmd == MB_FINAL) {
        if (memcmp(p + DM_FACT_AUTHOR_OFF, source, 32)) { DEBUG_WARN(DEBUG_CATEGORY_DM, "DM FINAL from non-author"); return; }
        uint8_t fact[MB_STORED_SIZE]; memcpy(fact, p + 8, 16); memcpy(fact + MB_STORED_RECIPIENT_OFF, p + DM_FACT_RECIPIENT_OFF, 64);
        mb_permit_take(mb->granted, source, fact, NULL);
    } else if (cmd == MB_CHECK) mb_permit_take(mb->granted, source, p, p + MB_STORED_SIZE);
    struct mb_control_job* job = u_calloc(1, sizeof(*job));
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM control allocation failed"); return; }
    job->owner = mb; job->inst = mb->inst; job->group = gid; job->sql.cmd = cmd;
    memcpy(job->sql.self, mb->inst->my_ed25519_pubkey, 32); memcpy(job->sql.peer, source, 32);
    memcpy(job->sql.input, p, len);
    struct dm_mail_limits limits = dm_mail_limits_read(mb->inst);
    job->sql.max_jobs = limits.jobs < limits.bytes / 512 ? limits.jobs : limits.bytes / 512;
    job->sql.now = (int64_t)ntp_time_get_seconds(mb->inst);
    job->next = mb->controls; mb->controls = job; mb->control_count++;
    if (!mb_control_current(job)) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM control denied cmd=%u", cmd); mb_control_cleanup(job); return;
    }
    if (db_async_can_write(mb->inst->db_worker)) {
        db_async_run(mb->inst->db_worker, &(struct db_async_task){.name="mailbox-control", .mode=DB_ASYNC_WRITE, .data=job,
            .work=mb_control_work, .guard=cmd == MB_STORED ? NULL : mb_control_current, .done=mb_control_done, .cleanup=mb_control_cleanup});
    } else {
        struct db_async_result result; mb_legacy_write(mb, mb_control_work, job, &result);
        mb_control_done(job, &result); mb_control_cleanup(job);
    }
}

/* Без действующего разрешения допустима только сверка прежней записи. */
static void mb_ticket_put(struct dm_mb_state* mb, uint64_t group, uint64_t source, const uint8_t ed[32], const uint8_t* data, size_t len) {
    const size_t prefix = MB_TOKEN_SIZE + MB_RECIPIENT_SIZE;
    if (len < prefix + DM_MSG_FIXED_HDR || len > prefix + DM_BODY_MAX ||
        !dm_peer_role_key(mb->inst, mb->inst->my_ed25519_pubkey, "supernode")) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM PUT denied: role or packet size=%zu", len); return;
    }
    const uint8_t* body = data + prefix;
    uint8_t fact[MB_STORED_SIZE]; memcpy(fact, body, 16);
    memcpy(fact + MB_STORED_RECIPIENT_OFF, data + MB_TOKEN_SIZE, 32);
    SHA256(body, len - prefix, fact + MB_STORED_HASH_OFF);
    if (!mb_permit_take(mb->granted, ed, fact, data)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM PUT without active grant, checking for exact duplicate");
        mb_control(mb, group, ed, MB_PUT, fact, sizeof(fact)); return;
    }
    mb_put_received(mb, group, source, ed, data + MB_TOKEN_SIZE, len - MB_TOKEN_SIZE, 0, data);
}

/* Никаких диапазонных ACK: одна квитанция подтверждает одно тело. */
static void mb_recv(struct ETCP_CONN* conn, struct ll_entry* entry) {
    if (!conn || !entry || !entry->dgram || entry->len <= ROUTER_SVC_PAYLOAD_OFF) {
        if (entry) { queue_dgram_free(entry); queue_entry_free(entry); }
        return;
    }
    struct dm_mb_state* mb = conn->instance->dm_mailbox;
    if (!mb || mb->inst->destroying || !mb->inst->chat_content_started) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: receive after stop", MB_ID); goto done;
    }
    uint64_t gid;
    memcpy(&gid, entry->dgram + ROUTER_SVC_GROUP_OFF, 8);
    const uint8_t* source_ed = entry->dgram + ROUTER_SVC_SRC_ED_OFF;
    uint64_t source = dm_wire_node_id(source_ed);
    const uint8_t* p = entry->dgram + ROUTER_SVC_PAYLOAD_OFF;
    size_t len = entry->len - ROUTER_SVC_PAYLOAD_OFF - 1;
    if (!(entry->dgram[ROUTER_SVC_FLAGS_OFF] & ROUTER_FLAG_SIGNED)) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: unsigned control source=%llu", MB_ID, (unsigned long long)source);
        goto done;
    }
    if (!topo_group_chat_key_allowed(mb->inst, gid, source_ed)) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: denied group=%llu source=%llu cmd=%u", MB_ID,
            (unsigned long long)gid, (unsigned long long)source, p[0]); goto done;
    }
    if (p[0] == MB_PUT) mb_ticket_put(mb, gid, source, source_ed, p + 1, len);
    else if (p[0] == MB_MEDIA_REQUEST) mb_put_received(mb, gid, source, source_ed, p + 1, len, 1, NULL);
    else if (p[0] == MB_MEDIA_FULL && len == MB_STORED_SIZE && dm_peer_role_key(mb->inst, source_ed, "supernode"))
        mb_pause(mb, source_ed, 1);
    else if (((p[0] == MB_OFFER || p[0] == MB_CLOSED || p[0] == MB_STORED) && len == MB_STORED_SIZE) ||
             ((p[0] == MB_CHECK || p[0] == MB_GRANT || p[0] == MB_FULL || p[0] == MB_EMPTY) && len == MB_TICKET_SIZE) ||
             (p[0] == MB_FINAL && len == DM_RECEIPT_SIZE))
        mb_control(mb, gid, source_ed, p[0], p + 1, len);
    else if (p[0] == MB_DELIVER) {
        if (len < DM_MSG_FIXED_HDR) { DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: short delivery", MB_ID); goto done; }
        if (!dm_peer_role_key(mb->inst, source_ed, "supernode")) {
            DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: delivery from non-supernode source=%llu", MB_ID, (unsigned long long)source);
            goto done;
        }
        struct mb_receive_job* job = u_calloc(1, sizeof(*job));
        if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox DELIVER allocation failed"); goto done; }
        job->owner = mb; job->inst = mb->inst; job->group = gid;
        memcpy(job->source_ed, source_ed, 32);
        job->next = mb->incoming; mb->incoming = job;
        dm_receive_submit(mb->inst, &(struct dm_receive_query){.body=p + 1, .size=len, .valid=mb_receive_current}, mb_delivered, job);
    } else if (p[0] == MB_RECEIPT && len == DM_RECEIPT_SIZE) {
        mb_receipt_received(mb, gid, source, source_ed, p + 1);
    } else DEBUG_WARN(DEBUG_CATEGORY_DM, "%s: invalid command=%u bytes=%zu", MB_ID, p[0], len);
done:
    queue_dgram_free(entry);
    queue_entry_free(entry);
}

static int mb_delivery_work(sqlite3* db, void* arg) { return dm_mail_batch_claim(db, arg); }
static int mb_delivery_current(void* arg) {
    struct mb_delivery_job* job = arg;
    return !job->inst->destroying && job->inst->chat_content_started && job->owner && job->inst->dm_mailbox == job->owner && job->owner->delivery == job;
}
static void mb_delivery_cleanup(void* arg) {
    struct mb_delivery_job* job = arg;
    if (job->owner) {
        if (job->owner->delivery != job) DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox delivery cleanup lost owner=%p", (void*)job->owner);
        else job->owner->delivery = NULL;
    }
    dm_mail_batch_clear(&job->batch); u_free(job);
}
/* После commit отправить собственные тела; stop внутри транспорта обнуляет слабого owner. */
static void mb_delivery_done(void* arg, const struct db_async_result* result) {
    struct mb_delivery_job* job = arg; int current = mb_delivery_current(job);
    if (result->status || !current) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox delivery complete status=%d rc=%d current=%d: %s",
            result->status, result->sqlite_code, current, result->message[0] ? result->message : "mailbox stopped/replaced"); return;
    }
    for (unsigned i = 0; i < job->batch.replies && mb_delivery_current(job); i++) {
        struct dm_mail_reply* r = &job->batch.reply[i];
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM mailbox retry cmd=%u peer=%s", r->cmd, sc_public_key_hex(r->node, (char[65]){0}));
        mb_send(job->owner, 0, r->node, r->cmd, r->data, r->size);
    }
    unsigned sent = 0;
    for (unsigned i = 0; i < job->batch.count && mb_delivery_current(job); i++) {
        const struct dm_mail_delivery* item = &job->batch.items[i];
        DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM mailbox delivery sender=%s recipient=%s seq=%llu bytes=%zu",
            sc_public_key_hex(item->author, (char[65]){0}), sc_public_key_hex(item->recipient, (char[65]){0}),
            (unsigned long long)item->seq, item->size);
        if (!mb_send(job->owner, 0, item->recipient, MB_DELIVER, item->body, item->size)) sent++;
    }
    if (job->batch.count) DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM mailbox batch committed count=%u sent=%u retry_at=%lld current=%d",
        job->batch.count, sent, (long long)(job->batch.now + 5), mb_delivery_current(job));
}

/* Один ожидающий WRITE на mailbox; таймер повторяет попытку также после FULL/OOM/SQL-ошибки. */
static void mb_tick(void* arg) {
    struct dm_mb_state* mb = arg; mb->timer = NULL;
    if (mb->inst->destroying || !mb->inst->chat_content_started) return;
    mb->timer = uasync_set_timeout(mb->inst->ua, 10000, mb, mb_tick, "dm_mailbox");
    if (!mb->timer) DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: retry timer allocation failed", MB_ID);
    if (mb->delivery) { DEBUG_TRACE(DEBUG_CATEGORY_DM, "DM mailbox delivery WRITE still pending"); return; }
    struct mb_delivery_job* job = u_calloc(1, sizeof(*job));
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox delivery job allocation failed"); return; }
    job->batch.now = (int64_t)ntp_time_get_seconds(mb->inst); job->owner = mb; job->inst = mb->inst; mb->delivery = job;
    if (db_async_can_write(mb->inst->db_worker)) {
        db_async_run(mb->inst->db_worker, &(struct db_async_task){.name="mailbox-delivery", .mode=DB_ASYNC_WRITE,
            .work=mb_delivery_work, .data=&job->batch, .done=mb_delivery_done, .cleanup=mb_delivery_cleanup, .guard=mb_delivery_current});
        return;
    }
    struct db_async_result result; mb_legacy_write(mb, mb_delivery_work, &job->batch, &result);
    mb_delivery_done(job, &result); mb_delivery_cleanup(job);
}

/* Новые таблицы протокола; прежний формат и диапазонные ACK не используются. */
int dm_mailbox_init(struct UTUN_INSTANCE* inst) {
    if (!inst || !inst->ua || (!inst->topo_sqlite_db && !db_async_can_write(inst->db_worker))) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: init without core/uasync/database", MB_ID); return -1;
    }
    if (inst->dm_mailbox) return 0;
    struct dm_mb_state* mb = u_calloc(1, sizeof(*mb));
    if (!mb) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: state allocation failed", MB_ID); return -1; }
    mb->inst = inst;
    mb->db = db_async_can_write(inst->db_worker) ? NULL : inst->topo_sqlite_db;
    if (mb->db && dm_mailbox_schema_init(inst)) goto fail;
    if (etcp_router_bind(inst, ETCP_RT_ID_DM_MAILBOX, mb_recv) != 0) goto fail;
    if (etcp_router_require_crypto(inst, ETCP_RT_ID_DM_MAILBOX, ROUTER_FLAG_SIGNED) ||
        etcp_router_set_authorize(inst, ETCP_RT_ID_DM_MAILBOX, topo_group_chat_key_allowed)) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: router policy setup failed", MB_ID);
        etcp_router_unbind(inst, ETCP_RT_ID_DM_MAILBOX); goto fail;
    }
    inst->dm_mailbox = mb;
    mb->media = dm_mailbox_media_create(inst);
    if (!mb->media) {
        etcp_router_unbind(inst, ETCP_RT_ID_DM_MAILBOX);
        inst->dm_mailbox = NULL;
        goto fail;
    }
    mb->timer = uasync_set_timeout(inst->ua, 10000, mb, mb_tick, "dm_mailbox");
    if (!mb->timer) {
        etcp_router_unbind(inst, ETCP_RT_ID_DM_MAILBOX);
        inst->dm_mailbox = NULL;
        goto fail;
    }
    struct dm_mail_limits limits = dm_mail_limits_read(inst);
    DEBUG_INFO(DEBUG_CATEGORY_DM, "%s: initialized, quota bytes=%lld jobs=%lld per peer=25%% open copies per target=2",
        MB_ID, (long long)limits.bytes, (long long)limits.jobs);
    return 0;
fail:
    DEBUG_ERROR(DEBUG_CATEGORY_DM, "%s: initialization failed", MB_ID);
    dm_mailbox_media_destroy(mb->media);
    u_free(mb);
    return -1;
}

/* Отменить таймер до освобождения owner, durable копии оставить в БД. */
void dm_mailbox_destroy(struct UTUN_INSTANCE* inst) {
    if (!inst || !inst->dm_mailbox) return;
    struct dm_mb_state* mb = inst->dm_mailbox;
    inst->dm_mailbox = NULL; /* Сначала запретить публикацию из любых завершаемых DB callbacks. */
    for (struct mb_control_job* job = mb->controls; job; job = job->next) job->owner = NULL;
    for (struct mb_receive_job* job = mb->incoming; job; job = job->next) job->owner = NULL;
    mb->incoming = NULL;
    for (struct mb_outgoing_job* job = mb->outgoing; job; job = job->next) job->owner = NULL;
    mb->outgoing = NULL;
    for (struct mb_receipt_job* job = mb->receipts; job; job = job->next) job->owner = NULL;
    mb->receipts = NULL;
    if (mb->delivery) { mb->delivery->owner = NULL; mb->delivery = NULL; }
    while (mb->puts) {
        struct mb_put_job* job = mb->puts; mb->puts = job->next; job->owner = NULL;
        if (job->tx) db_tx_abort(job->tx, NULL);
    }
    if (mb->timer) uasync_cancel_timeout(inst->ua, mb->timer);
    dm_mailbox_media_destroy(mb->media);
    etcp_router_unbind(inst, ETCP_RT_ID_DM_MAILBOX);
    DEBUG_INFO(DEBUG_CATEGORY_DM, "%s: destroyed, pending retained", MB_ID);
    u_free(mb);
}

/* Для текста сначала предлагаем реквизиты. Один занятый S не блокирует выбор другого. */
static int mb_offer_send(struct dm_mb_state* mb, const struct mb_outgoing_sql* sql, const uint8_t* data, size_t size) {
    struct UTUN_INSTANCE* inst = mb->inst; struct TOPO_GROUPS* groups = inst->topo_groups;
    if (sql->assigned >= 2) return 0;
    uint64_t route;
    if (sql->assigned && sql->stored && dm_peer_role_key(inst, sql->node, "supernode") &&
        dm_route_group_key(inst, sql->node, 0, &route, ETCP_RT_ID_DM_MAILBOX)) return 0;
    uint64_t now = get_time_us();
    for (struct ll_entry* e = groups && groups->group_list ? groups->group_list->head : NULL; e; e = e->next) {
        struct TOPO_GROUP* group = (struct TOPO_GROUP*)e; size_t cursor = 0; uint8_t ed[32];
        if (!topo_group_chat_key_allowed(inst, group->group_id, inst->my_ed25519_pubkey)) continue;
        while (group_policy_role_key_next(inst, group->channel_id, GROUP_MEMBER_SUPERNODE, &cursor, ed)) {
            if (!memcmp(ed, inst->my_ed25519_pubkey, 32) || !memcmp(ed, sql->recipient_ed, 32) ||
                (sql->assigned && !memcmp(ed, sql->node, 32))) continue;
            unsigned i = 0;
            for (; i < 16; i++) if (mb->cooldown[i].until > now && mb->cooldown[i].media == sql->media &&
                !memcmp(mb->cooldown[i].peer, ed, 32)) break;
            if (i < 16) continue;
            if (!sql->media && !mb_permit_add(mb->offered, ed, data, NULL)) return -1;
            int rc = mb_send(mb, group->group_id, ed, sql->media ? MB_MEDIA_REQUEST : MB_OFFER, data, size);
            if (!rc) return 0;
            if (inst->destroying || !inst->chat_content_started || inst->dm_mailbox != mb) {
                DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM placement stopped during send"); return -1;
            }
            if (!sql->media) mb_permit_take(mb->offered, ed, data, NULL);
        }
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM placement waits for S recipient=%016llx media=%d active=%d",
        (unsigned long long)sql->recipient, sql->media, sql->assigned);
    return -1;
}
/* Проверить подпись и точную ещё действующую durable задачу; удалённая история не оживает из позднего READ. */
static int mb_outgoing_work(sqlite3* db, void* arg) {
    struct mb_outgoing_sql* sql = arg; int rc = dm_store_verify_message_for(db, sql->recipient, sql->recipient_ed, sql->body, sql->size);
    if (rc) return rc;
    uint64_t number, seq; memcpy(&number, sql->body, 8); memcpy(&seq, sql->body + 8, 8);
    char conv[64]; snprintf(conv, sizeof(conv), "%llu", (unsigned long long)number); sqlite3_stmt* st = NULL;
    const char* query = sql->media ?
        "SELECT f.body FROM dm_files f JOIN dm_conversations c USING(conv_id) LEFT JOIN dm_history h USING(conv_id)"
        " WHERE f.conv_id=? AND f.seq=? AND f.author=? AND f.dir=1 AND c.closed=0 AND COALESCE(h.hidden,0)=0" :
        "SELECT o.body,a.node,a.stored FROM dm_outbox o JOIN dm_conversations c USING(conv_id) LEFT JOIN dm_history h USING(conv_id)"
        " JOIN dm_delivery d ON d.conv_id=o.conv_id AND d.seq=o.seq"
        " LEFT JOIN dm_mail_assignments a ON a.sender=d.author AND a.recipient=d.recipient AND a.seq=d.seq"
        " WHERE o.conv_id=? AND o.seq=? AND d.author=? AND d.recipient=? AND d.receipt IS NULL"
        " AND c.closed=0 AND COALESCE(h.hidden,0)=0";
    rc = sqlite3_prepare_v2(db, query, -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, conv, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int64(st, 2, (sqlite3_int64)seq);
    if (!rc) rc = sqlite3_bind_blob(st, 3, sql->self, 32, SQLITE_STATIC);
    if (!rc && !sql->media) rc = sqlite3_bind_blob(st, 4, sql->recipient_ed, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        rc = SQLITE_CONSTRAINT;
        if (sqlite3_column_type(st, 0) == SQLITE_BLOB && sqlite3_column_bytes(st, 0) == (int)sql->size) {
            const void* body = sqlite3_column_blob(st, 0);
            rc = !body ? SQLITE_NOMEM : !memcmp(body, sql->body, sql->size) ? SQLITE_OK : SQLITE_CONSTRAINT;
        }
        if (!rc && !sql->media && sqlite3_column_type(st, 1) != SQLITE_NULL) {
            const void* node = sqlite3_column_blob(st, 1);
            if (!node || sqlite3_column_bytes(st, 1) != 32) rc = SQLITE_CORRUPT;
            else {
                memcpy(sql->node, node, 32); sql->stored = sqlite3_column_int(st, 2);
                rc = sqlite3_step(st);
                if (rc == SQLITE_ROW || rc == SQLITE_DONE) { sql->assigned = rc == SQLITE_ROW ? 2 : 1; rc = SQLITE_OK; }
            }
        }
    } else if (rc == SQLITE_DONE) rc = SQLITE_ABORT;
    int final = sqlite3_finalize(st); if (!rc) rc = final;
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox outgoing check conv=%s seq=%llu recipient=%016llx media=%d rc=%d finalize=%d: %s",
        conv, (unsigned long long)seq, (unsigned long long)sql->recipient, sql->media, rc, final,
        (sqlite3_errcode(db) & 255) == (rc & 255) ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    return rc;
}
static int mb_outgoing_current(void* arg) {
    struct mb_outgoing_job* job = arg;
    return job->owner && !job->inst->destroying && job->inst->chat_content_started && job->inst->dm_mailbox == job->owner;
}
static void mb_outgoing_cleanup(void* arg) {
    struct mb_outgoing_job* job = arg;
    if (job->owner) {
        struct mb_outgoing_job** slot = &job->owner->outgoing;
        while (*slot && *slot != job) slot = &(*slot)->next;
        if (*slot) *slot = job->next;
        else DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox outgoing cleanup lost owner=%p", (void*)job->owner);
    }
    u_free(job);
}
/* Только MEDIA_REQUEST несёт описание файла сразу. Текст будет заново прочитан при GRANT. */
static int mb_outgoing_send(struct dm_mb_state* mb, const struct mb_outgoing_sql* sql) {
    if (!sql->media) {
        uint8_t fact[MB_STORED_SIZE];
        memcpy(fact, sql->body, 16); memcpy(fact + MB_STORED_RECIPIENT_OFF, sql->recipient_ed, MB_RECIPIENT_SIZE);
        SHA256(sql->body, sql->size, fact + MB_STORED_HASH_OFF);
        return mb_offer_send(mb, sql, fact, sizeof(fact));
    }
    uint8_t body[MB_RECIPIENT_SIZE + DM_BODY_MAX];
    memcpy(body, sql->recipient_ed, MB_RECIPIENT_SIZE); memcpy(body + MB_RECIPIENT_SIZE, sql->body, sql->size);
    return mb_offer_send(mb, sql, body, sql->size + MB_RECIPIENT_SIZE);
}
static void mb_outgoing_done(void* arg, const struct db_async_result* result) {
    struct mb_outgoing_job* job = arg; int current = mb_outgoing_current(job);
    if (result->status || !current) {
        DEBUG_WARN(DEBUG_CATEGORY_DM, "DM mailbox outgoing complete recipient=%016llx media=%d status=%d sqlite=%d current=%d: %s",
            (unsigned long long)job->sql.recipient, job->sql.media, result->status, result->sqlite_code, current,
            result->message[0] ? result->message : "mailbox stopped/replaced"); return;
    }
    int rc = mb_outgoing_send(job->owner, &job->sql);
    DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM mailbox outgoing verified recipient=%016llx media=%d bytes=%zu sent=%d",
        (unsigned long long)job->sql.recipient, job->sql.media, job->sql.size, !rc);
}
/* READONLY backend остаётся единственным legacy writer; RW никогда не обращается к нему при ошибке. */
static int mb_outgoing_submit(struct UTUN_INSTANCE* inst, uint64_t recipient, const uint8_t* recipient_ed, int media, const uint8_t* msg, size_t len) {
    struct dm_mb_state* mb = inst ? inst->dm_mailbox : NULL; struct dm_message_view view;
    if (!mb || inst->destroying || !inst->chat_content_started || !recipient || !recipient_ed || !memcmp(recipient_ed, inst->my_ed25519_pubkey, 32) || !msg || len > DM_MEDIA_BODY_MAX ||
        dm_message_parse(msg, len, &view) || view.size != len || memcmp(view.author_ed, inst->my_ed25519_pubkey, 32) || (media && !view.media)) {
        DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox outgoing: invalid owner/recipient/author/body media=%d bytes=%zu", media, len); return -1;
    }
    struct mb_outgoing_sql sql = {.recipient=recipient, .body=msg, .size=len, .media=media};
    memcpy(sql.self, inst->my_ed25519_pubkey, 32);
    memcpy(sql.recipient_ed, recipient_ed, MB_RECIPIENT_SIZE);
    if (!db_async_can_write(inst->db_worker)) {
        /* Синхронный заказ файла принимает и отдельное подписанное описание, без строки outbox. */
        if (media ? dm_store_verify_message_for(mb->db, sql.recipient, sql.recipient_ed, sql.body, sql.size) :
                    mb_outgoing_work(mb->db, &sql)) return -1;
        return mb_outgoing_send(mb, &sql);
    }
    struct mb_outgoing_job* job = u_calloc(1, sizeof(*job) + len);
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox outgoing allocation failed bytes=%zu", len); return -1; }
    job->inst = inst; job->owner = mb; job->next = mb->outgoing; mb->outgoing = job;
    memcpy(job->body, msg, len);
    job->sql = sql; job->sql.body = job->body;
    db_async_run(inst->db_worker, &(struct db_async_task){.name="mailbox-outgoing", .mode=DB_ASYNC_READ,
        .work=mb_outgoing_work, .data=&job->sql, .guard=mb_outgoing_current, .done=mb_outgoing_done, .cleanup=mb_outgoing_cleanup});
    return 0;
}

/* Исходящее тело остаётся у A до подписанного подтверждения B. */
int dm_mailbox_put(struct UTUN_INSTANCE* inst, const uint8_t recipient_ed[32], const uint8_t* msg, size_t len) {
    if (!recipient_ed) { DEBUG_ERROR(DEBUG_CATEGORY_DM, "DM mailbox PUT: missing recipient key"); return -1; }
    return mb_outgoing_submit(inst, dm_wire_node_id(recipient_ed), recipient_ed, 0, msg, len);
}

/* OFFER файла может прийти напрямую или через координатора. Ответ видят только эти участники. */
void dm_mailbox_offer_receipt(struct UTUN_INSTANCE* inst, const uint8_t issuer[32], const uint8_t* receipt) {
    struct dm_mb_state* mb = inst ? inst->dm_mailbox : NULL;
    if (!mb) { DEBUG_DEBUG(DEBUG_CATEGORY_DM, "DM file OFFER receipt skipped: mailbox stopped"); return; }
    const uint8_t* author = receipt + DM_FACT_AUTHOR_OFF;
    mb_send(mb, 0, author, MB_RECEIPT, receipt, DM_RECEIPT_SIZE);
    if (inst->dm_mailbox == mb && memcmp(issuer, author, 32) && memcmp(issuer, inst->my_ed25519_pubkey, 32))
        mb_send(mb, 0, issuer, MB_RECEIPT, receipt, DM_RECEIPT_SIZE);
}
int dm_mailbox_store_file(struct UTUN_INSTANCE* inst, const uint8_t recipient[32], const uint8_t* msg, size_t len) {
    return mb_outgoing_submit(inst, dm_wire_node_id(recipient), recipient, 1, msg, len);
}
