#include <stdlib.h>
#include <openssl/crypto.h>
#include "../../lib/db_async.h"
#include "../../lib/mem.h"
#include "../../lib/u_async.h"
#include "../utun_instance.h"
#include "../attachments/download.h"
#include "../dm/dm_history.h"
#include "../dm/dm_media.h"
#include "../dm/dm_store.h"
#include "../media_async/encrypted_file.h"
#include "../media_async/media_async.h"
#include "../media_async/media_crypto.h"
#include "../media_delivery/media_download.h"
#include "chat_core_priv.h"
#include "chat_media_priv.h"

struct media_read {
    struct chat_media_watch* watch; /* Только uasync, обнуляется при отписке. */
    struct dm_store_identity identity;
    struct chat_media_snapshot value;
    int direction;
    enum attachment_kind kind;
    int64_t local_id;
};

struct chat_media_watch {
    struct chat_media_watch* next;
    struct UTUN_INSTANCE* inst;
    struct chat_media_listener listener;
    struct timeout_node* timer;
    struct media_read* reading;
    struct chat_media_snapshot last;
    char pin[1024]; /* Может быть известен до публикации READY. */
    struct chat_media_ref ref;
    enum chat_media_error failure;
    enum attachment_kind kind;
    int direction, persistent, dirty, published;
    unsigned flags;
};

const char* chat_media_state_name(enum chat_media_state state) {
    static const char* names[] = {"idle","queued","wait_source","downloading","verifying","wait_key","decrypting","ready","failed","unavailable"};
    return (unsigned)state < sizeof(names)/sizeof(*names) ? names[state] : "unknown";
}
const char* chat_media_error_name(enum chat_media_error error) {
    static const char* names[] = {"ok","end","missing","denied","archived","database","transfer","invalid","stopped"};
    return (unsigned)error < sizeof(names)/sizeof(*names) ? names[error] : "unknown";
}

static void media_fail(struct chat_media_snapshot* s, enum chat_media_error error) {
    s->path[0] = 0;
    s->state = error == CHAT_MEDIA_DATABASE || error == CHAT_MEDIA_TRANSFER || error == CHAT_MEDIA_INVALID ?
        CHAT_MEDIA_FAILED : CHAT_MEDIA_UNAVAILABLE;
    s->error = error;
}
static const char* media_text(sqlite3_stmt* st, int i) {
    const char* value = (const char*)sqlite3_column_text(st, i);
    return value ? value : "";
}
static int media_ready(struct chat_media_snapshot* s, const char* path, int64_t expected) {
    if (!*path || strlen(path) >= sizeof(s->path)) return 0;
    int64_t size = ma_file_size(path);
    if (size < 0 || (expected >= 0 && size != expected)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Media copy missing or changed path=%s size=%lld expected=%lld", path, (long long)size, (long long)expected);
        return 0;
    }
    strcpy(s->path, path);
    s->size = (uint64_t)size;
    s->state = CHAT_MEDIA_READY;
    s->received = s->total;
    return 1;
}
static enum attachment_kind media_kind(const char* type) {
    if (!strncmp(type, "video/", 6)) return ATTACHMENT_VIDEO;
    if (!strncmp(type, "voice", 5) || !strcmp(type, "audio/opus")) return ATTACHMENT_VOICE;
    if (!strcmp(type, "image/jpeg")) return ATTACHMENT_JPEG;
    if (!strcmp(type, "image/png")) return ATTACHMENT_PNG;
    return ATTACHMENT_FILE;
}
static unsigned media_param(const char* body, const char* field) {
    const char* start = strstr(body, field);
    return start ? (unsigned)strtoul(start + strlen(field), NULL, 10) : 0;
}

/* Курсор задаётся постоянным ключом. Фильтруем до разбора манифеста и stat выбранной строки. */
static int group_row(sqlite3* db, sqlite3_stmt* st, struct media_read* r) {
    struct chat_media_snapshot* s = &r->value;
    const char* type = media_text(st, 4);
    const char* body = media_text(st, 5);
    const char* sep = strchr(body, '|');
    if (!sep || !strcmp(type, "text") || !strcmp(type, "text/plain") || !strcmp(type, "voice_transcription")) return SQLITE_ROW;
    int encrypted = !strcmp(type, ENCRYPTED_ATTACHMENT_TYPE);
    if (encrypted) type = media_text(st, 8);
    enum attachment_kind kind = *type ? media_kind(type) : 0;
    if (r->kind && kind != r->kind) return SQLITE_ROW;
    if (sqlite3_column_bytes(st, 0) != 32 || sqlite3_column_bytes(st, 1) != 32) return SQLITE_CORRUPT;
    memcpy(s->ref.message, sqlite3_column_blob(st, 0), 32);
    memcpy(s->author, sqlite3_column_blob(st, 1), 32);
    s->timestamp = sqlite3_column_int64(st, 2);
    r->local_id = sqlite3_column_int64(st, 3);
    snprintf(s->mime, sizeof(s->mime), "%s", type);
    struct media_index_result manifest;
    if (attachment_manifest_parse(body, &manifest)) { media_fail(s, CHAT_MEDIA_INVALID); return SQLITE_OK; }
    memcpy(s->object, manifest.media_id, 16);
    s->total = manifest.file_size;
    media_index_result_free(&manifest);
    const char* status = media_text(st, 6);
    if (encrypted) {
        if (sqlite3_column_bytes(st, 11) && attachment_decode(sqlite3_column_blob(st, 11), sqlite3_column_bytes(st, 11), &s->info)) {
            media_fail(s, CHAT_MEDIA_INVALID); return SQLITE_OK;
        }
        if (sqlite3_column_int(st, 9) && s->info.kind && media_ready(s, media_text(st, 10), -1)) return SQLITE_OK;
        int request = sqlite3_column_int(st, 16);
        if (request == 3 && !sqlite3_column_int(st, 15)) media_fail(s, CHAT_MEDIA_DENIED);
        else if (sqlite3_column_int(st, 12)) media_fail(s, CHAT_MEDIA_INVALID);
        else if (sqlite3_column_int(st, 14)) s->state = CHAT_MEDIA_DECRYPTING;
        else if (sqlite3_column_int(st, 13) || !strcmp(status, "fl")) {
            s->received = s->total;
            s->state = sqlite3_column_int(st, 15) ? CHAT_MEDIA_VERIFYING : CHAT_MEDIA_WAIT_KEY;
        } else if (!strcmp(status, "er")) media_fail(s, CHAT_MEDIA_TRANSFER);
        else if (request == 0 || request == 1) s->state = CHAT_MEDIA_WAIT_KEY;
        return SQLITE_OK;
    }
    s->size = s->total;
    s->info.kind = kind;
    if (*body == '*' && sep > body + 1) b64_decode(body + 1, sep - body - 1, (uint8_t*)s->info.name, sizeof(s->info.name) - 1);
    else snprintf(s->info.name, sizeof(s->info.name), "%.*s", (int)(sep - body), body);
    s->info.duration_ms = media_param(sep, "|dur=");
    if (kind == ATTACHMENT_VOICE && !strncmp(s->info.name, "wf=", 3)) {
        s->info.duration_ms = media_param(s->info.name, ";dur=");
        if (strcspn(s->info.name + 3, ";") == ATTACHMENT_WAVE_SIZE)
            memcpy(s->info.waveform, s->info.name + 3, ATTACHMENT_WAVE_SIZE);
        strcpy(s->info.name, "voice.opus");
    }
    s->info.width = media_param(sep, "|w=");
    s->info.height = media_param(sep, "|h=");
    const char* filename = media_text(st, 7);
    if (!strcmp(status, "er")) media_fail(s, CHAT_MEDIA_TRANSFER);
    if (!strcmp(status, "fl") && *filename) {
        char base[MEDIA_BASE_MAX], relative[MEDIA_PATH_MAX], path[MEDIA_PATH_MAX];
        int rc = media_index_base_read(db, base);
        if (rc) return rc;
        if (strpbrk(filename, "/\\") || strlen(filename) > 255) return SQLITE_CORRUPT;
        snprintf(relative, sizeof(relative), "media/%s/%s", s->ref.space, filename);
        if (media_index_path(base, relative, path)) return SQLITE_CORRUPT;
        media_ready(s, path, (int64_t)s->total);
    }
    return SQLITE_OK;
}

static int dm_row(sqlite3_stmt* st, struct media_read* r, const struct dm_conv* conv) {
    struct chat_media_snapshot* s = &r->value;
    int length = sqlite3_column_bytes(st, 3);
    if (sqlite3_column_bytes(st, 0) != 32 || length < DM_TAG_SIZE || length > DM_DATA_MAX + DM_TAG_SIZE) return SQLITE_CORRUPT;
    const uint8_t* author = sqlite3_column_blob(st, 0);
    uint64_t seq = sqlite3_column_int64(st, 1);
    uint8_t nonce[DM_NONCE_SIZE], plain[DM_DATA_MAX]; size_t size = 0;
    const uint8_t* keys;
    struct attachment_info info = {0};
    dm_build_nonce(chat_numeric_id(s->ref.space), author, seq, nonce);
    int bad = media_ccm_decrypt(conv->content_key, nonce, sqlite3_column_blob(st, 3), length, plain, &size) ||
        dm_media_metadata_decode(plain, size, &info, &keys);
    OPENSSL_cleanse(plain, sizeof(plain));
    if (bad) return SQLITE_CORRUPT;
    if (r->kind && r->kind != info.kind) return SQLITE_ROW;
    s->info = info;
    strcpy(s->mime, attachment_info_content_type(&info));
    memcpy(s->author, author, 32);
    memcpy(s->ref.message, author, 32);
    s->ref.seq = seq;
    s->timestamp = sqlite3_column_int64(st, 2);
    if (sqlite3_column_bytes(st, 4) != 16) { media_fail(s, CHAT_MEDIA_MISSING); return SQLITE_OK; }
    memcpy(s->object, sqlite3_column_blob(st, 4), 16);
    int ready = sqlite3_column_int(st, 5);
    int64_t bytes = sqlite3_column_int64(st, 8);
    if (bytes < 0 || (uint64_t)bytes > DM_MEDIA_MAX_SIZE) return SQLITE_CORRUPT;
    s->size = (uint64_t)bytes;
    s->total = dm_media_cipher_size(s->size);
    if (ready == 1 && media_ready(s, media_text(st, 7), bytes)) return SQLITE_OK;
    if (conv->closed) media_fail(s, CHAT_MEDIA_ARCHIVED);
    else if (ready < 0) media_fail(s, CHAT_MEDIA_MISSING);
    else if (sqlite3_column_int(st, 6)) s->state = CHAT_MEDIA_QUEUED;
    else if (sqlite3_column_int(st, 9)) s->state = CHAT_MEDIA_WAIT_SOURCE;
    return SQLITE_OK;
}

static int media_read_work(sqlite3* db, void* data) {
    struct media_read* r = data;
    struct chat_media_ref* ref = &r->value.ref;
    int dm = ref->generation != 0, rc = SQLITE_OK;
    struct dm_conv conv = {0};
    sqlite3_stmt* st = NULL;
    const char* op = r->direction > 0 ? ">" : "<";
    const char* order = r->direction > 0 ? "ASC" : "DESC";
    char sql[2048], filter[512];
    if (dm) {
        uint64_t generation; int hidden, found;
        rc = dm_history_state_read(db, ref->space, &generation, &hidden);
        if (rc) goto done;
        if (hidden || generation != ref->generation) { media_fail(&r->value, CHAT_MEDIA_MISSING); goto done; }
        rc = dm_store_conv_read(db, &r->identity, ref->space, &conv, &found);
        if (rc || !found) { media_fail(&r->value, CHAT_MEDIA_MISSING); goto done; }
        snprintf(filter, sizeof(filter), "(m.ts,m.seq,m.author)%s(SELECT ts,seq,author FROM dm_messages WHERE conv_id=?1 AND author=?2 AND seq=?3)"
            " ORDER BY m.ts %s,m.seq %s,m.author %s", op, order, order, order);
        snprintf(sql, sizeof(sql), "SELECT m.author,m.seq,m.ts,m.data,f.id,f.ready,f.downloading,f.local_path,f.plain_size,f.manual"
            " FROM dm_messages m LEFT JOIN dm_files f USING(conv_id,author,seq) WHERE m.conv_id=?1 AND m.ct='file' AND %s",
            r->direction ? filter : "m.author=?2 AND m.seq=?3");
    } else {
        snprintf(filter, sizeof(filter), "(h.timestamp,h.message_id)%s(SELECT timestamp,message_id FROM chat_history WHERE channel_id=?1 AND message_id=?2)"
            " ORDER BY h.timestamp %s,h.message_id %s", op, order, order);
        snprintf(sql, sizeof(sql), "SELECT h.message_id,h.accepted_key,h.timestamp,h.id,json_extract(h.data,'$.ct'),json_extract(h.data,'$.d'),"
            "json_extract(nullif(h.local_attrs,''),'$.st'),json_extract(nullif(h.local_attrs,''),'$.fp'),"
            "a.content_type,a.ready,a.plain_path,a.info,a.error,a.downloaded,a.decrypting,length(a.key),"
            "coalesce((SELECT state FROM attachment_key_requests WHERE channel=?1 AND message_id=h.message_id AND incoming=0 LIMIT 1),-1)"
            " FROM chat_history h LEFT JOIN attachment_keys a ON a.channel=?1 AND a.message_id=h.message_id"
            " WHERE h.channel_id=?1 AND h.hidden=0 AND %s", r->direction ? filter : "h.message_id=?2");
    }
    rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, ref->space, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, ref->message, 32, SQLITE_TRANSIENT);
    if (!rc && dm) rc = sqlite3_bind_int64(st, 3, ref->seq);
    if (!rc) while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        rc = dm ? dm_row(st, r, &conv) : group_row(db, st, r);
        if (rc != SQLITE_ROW) break;
    }
    if (rc == SQLITE_DONE) { media_fail(&r->value, r->direction ? CHAT_MEDIA_END : CHAT_MEDIA_MISSING); rc = SQLITE_OK; }
done:
    OPENSSL_cleanse(&conv, sizeof(conv));
    int final = sqlite3_finalize(st);
    if (!rc) rc = final;
    if (rc) DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Media history read space=%.16s direction=%d rc=%d %s", ref->space, r->direction, rc, sqlite3_errmsg(db));
    return rc;
}

/* Сетевые счётчики читаем только в uasync. Для прогресса не требуется обращаться к SQLite. */
static void media_progress(struct UTUN_INSTANCE* inst, struct chat_media_snapshot* s) {
    if (s->state == CHAT_MEDIA_READY || s->state == CHAT_MEDIA_UNAVAILABLE || !s->total) return;
    if (s->ref.generation) {
        int phase = dm_media_progress(inst, s->object, &s->received);
        if (phase) {
            s->state = phase == 1 ? CHAT_MEDIA_DOWNLOADING : CHAT_MEDIA_DECRYPTING;
            s->error = CHAT_MEDIA_OK;
        } else if (s->state == CHAT_MEDIA_DOWNLOADING || s->state == CHAT_MEDIA_QUEUED || s->state == CHAT_MEDIA_DECRYPTING) {
            s->state = CHAT_MEDIA_WAIT_SOURCE; s->received = 0;
        }
        return;
    }
    uint64_t group = topo_groups_channel_slot(inst->topo_groups, s->ref.space);
    for (struct ll_entry* e = inst->md.downloads ? inst->md.downloads->head : NULL; e; e = e->next) {
        struct media_download* dl = (void*)e->data;
        if (dl->group_id != group || memcmp(dl->media_id, s->object, 16)) continue;
        s->received = 0;
        int waiting = 0;
        for (int i = 0; i < dl->num_blocks; i++) {
            s->received += dl->blocks[i].bytes_received;
            waiting |= dl->blocks[i].waiting_until != 0;
        }
        s->state = dl->assembling || dl->assembled ? CHAT_MEDIA_VERIFYING : dl->inflight ? CHAT_MEDIA_DOWNLOADING :
            waiting || dl->started || dl->query_deadline_tb ? CHAT_MEDIA_WAIT_SOURCE : CHAT_MEDIA_QUEUED;
        s->error = CHAT_MEDIA_OK;
        return;
    }
    if (attachment_chat_download_active(inst, s->ref.space, s->ref.message)) {
        s->state = CHAT_MEDIA_QUEUED;
        s->error = CHAT_MEDIA_OK;
    }
}

static struct chat_media_watch** media_slot(struct UTUN_INSTANCE* inst, struct chat_media_listener l) {
    struct chat_media_watch** slot = &CC(inst)->media_watches;
    while (*slot) {
        struct chat_media_listener other = (*slot)->listener;
        if (other.id == l.id && other.callback == l.callback && other.arg == l.arg) break;
        slot = &(*slot)->next;
    }
    return slot;
}
void chat_media_unsubscribe(struct UTUN_INSTANCE* inst, struct chat_media_listener listener) {
    if (!inst || !CC(inst)) return;
    struct chat_media_watch** slot = media_slot(inst, listener);
    struct chat_media_watch* w = *slot;
    if (!w) return;
    *slot = w->next;
    if (w->reading) w->reading->watch = NULL;
    uasync_cancel_timeout(inst->ua, w->timer);
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "Media detached id=%llu space=%.16s", (unsigned long long)listener.id, w->ref.space);
    u_free(w);
}

static void media_publish(struct chat_media_watch* w, struct chat_media_snapshot s) {
    struct chat_media_listener l = w->listener;
    if (w->persistent) {
        if (w->dirty || w->failure) uasync_timer_set(w->timer, 1);
        else if (s.state == CHAT_MEDIA_QUEUED || s.state == CHAT_MEDIA_WAIT_SOURCE || s.state == CHAT_MEDIA_DOWNLOADING)
            uasync_timer_set(w->timer, 1000);
        if (w->published && !memcmp(&s, &w->last, sizeof(s))) return;
    }
    if (!w->published || s.state != w->last.state || s.error != w->last.error)
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Media id=%llu space=%.16s state=%s reason=%s bytes=%llu/%llu",
            (unsigned long long)l.id, s.ref.space, chat_media_state_name(s.state), chat_media_error_name(s.error),
            (unsigned long long)s.received, (unsigned long long)s.total);
    if ((w->flags & CHAT_MEDIA_PIN) && s.state == CHAT_MEDIA_READY) strcpy(w->pin, s.path);
    w->last = s;
    w->published = 1;
    if (!w->persistent) chat_media_unsubscribe(w->inst, l);
    l.callback(l.arg, l.id, &s); /* Может снять любую подписку, включая эту. */
}
static void media_read_done(void* data, const struct db_async_result* result) {
    struct media_read* r = data;
    struct chat_media_watch* w = r->watch;
    if (!w) return;
    w->reading = NULL;
    if (w->dirty || w->failure) { uasync_timer_set(w->timer, 1); return; }
    struct chat_media_snapshot* s = &r->value;
    if (result->status) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Media snapshot failed space=%.16s code=%d status=%d", w->ref.space, result->sqlite_code, result->status);
        media_fail(s, result->sqlite_code == SQLITE_CORRUPT ? CHAT_MEDIA_INVALID : CHAT_MEDIA_DATABASE);
    } else {
        media_progress(w->inst, s);
        if ((w->flags & CHAT_MEDIA_FETCH) && s->state != CHAT_MEDIA_READY && s->state != CHAT_MEDIA_UNAVAILABLE) {
            w->flags &= ~CHAT_MEDIA_FETCH;
            const struct chat_media_ref* ref = &w->ref;
            int rc = ref->generation ? dm_media_action(w->inst, ref->space, ref->message, ref->seq, 0, ref->generation) :
                chat_media_request_group(w->inst, ref->space, r->local_id, ref->message);
            if (rc) {
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Media request rejected space=%.16s rc=%d", ref->space, rc);
                media_fail(s, CHAT_MEDIA_TRANSFER);
            } else if (s->state == CHAT_MEDIA_IDLE || s->state == CHAT_MEDIA_FAILED) {
                s->state = CHAT_MEDIA_QUEUED; s->error = CHAT_MEDIA_OK;
            }
        }
        w->flags &= ~CHAT_MEDIA_FETCH;
    }
    media_publish(w, *s);
}
static void media_read_free(void* data) {
    OPENSSL_cleanse(data, sizeof(struct media_read));
    u_free(data);
}
static void media_tick(void* arg) {
    struct chat_media_watch* w = arg;
    if (w->reading) return;
    struct chat_media_snapshot s = w->last;
    if (w->failure) {
        media_fail(&s, w->failure); w->failure = CHAT_MEDIA_OK; w->dirty = 0;
        media_publish(w, s); return;
    }
    if (!w->dirty) { media_progress(w->inst, &s); media_publish(w, s); return; }
    w->dirty = 0;
    struct media_read* r = u_calloc(1, sizeof(*r));
    if (!r) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Media snapshot allocation failed");
        media_fail(&s, CHAT_MEDIA_DATABASE); media_publish(w, s); return;
    }
    w->reading = r; r->watch = w; r->value.ref = w->ref; r->direction = w->direction; r->kind = w->kind;
    struct UTUN_INSTANCE* inst = w->inst;
    if (w->ref.generation) {
        r->identity.node = inst->node_id;
        memcpy(r->identity.ed, inst->my_ed25519_pubkey, 32);
        memcpy(r->identity.x, inst->my_keys.public_key, 32);
        memcpy(r->identity.private_key, inst->my_keys.private_key, 32);
    }
    if (inst->db_worker) {
        db_async_run(inst->db_worker, &(struct db_async_task){.name="chat-media",.mode=DB_ASYNC_READ,.data=r,
            .work=media_read_work,.done=media_read_done,.cleanup=media_read_free});
    } else {
        int rc = media_read_work(CC(inst)->db, r);
        media_read_done(r, &(struct db_async_result){.status=rc != SQLITE_OK, .sqlite_code=rc});
        media_read_free(r);
    }
}
static int media_valid(const struct chat_media_ref* ref) {
    if (!ref || !memchr(ref->space, 0, sizeof(ref->space)) || !memcmp(ref->message, (uint8_t[32]){0}, 32)) return 0;
    if (!ref->generation) return !ref->seq && chat_channel_valid(ref->space);
    return ref->generation <= INT64_MAX && ref->seq && ref->seq <= INT64_MAX && chat_numeric_id(ref->space);
}
static int media_request(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, struct chat_media_listener l,
                         unsigned flags, int persistent, enum attachment_kind kind, int direction) {
    if (!inst || !CC(inst) || !CC(inst)->initialized || inst->destroying || !media_valid(ref) || !l.id || !l.callback ||
        (flags & ~(CHAT_MEDIA_FETCH | CHAT_MEDIA_PIN)) || (unsigned)kind > ATTACHMENT_PNG || *media_slot(inst, l)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Media invalid request, duplicate id or stopped chat id=%llu", (unsigned long long)l.id);
        return -1;
    }
    struct chat_media_watch* w = u_calloc(1, sizeof(*w));
    if (!w || !(w->timer = uasync_reserve_timer(inst->ua, w, media_tick, "chat-media"))) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "Media request allocation failed"); u_free(w); return -1;
    }
    w->ref = w->last.ref = *ref; w->listener = l; w->inst = inst;
    w->flags = flags; w->kind = kind; w->direction = direction; w->persistent = persistent; w->dirty = 1;
    w->next = CC(inst)->media_watches; CC(inst)->media_watches = w;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "Media request id=%llu space=%.16s direction=%d kind=%d subscribe=%d flags=%u",
        (unsigned long long)l.id, ref->space, direction, kind, persistent, flags);
    uasync_timer_set(w->timer, 1);
    return 0;
}
int chat_media_get(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, struct chat_media_listener l) {
    return media_request(inst, ref, l, 0, 0, 0, 0);
}
int chat_media_find_adjacent(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, enum attachment_kind kind,
                             int direction, struct chat_media_listener l) {
    if (direction != 1 && direction != -1) { DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Media invalid direction=%d", direction); return -1; }
    return media_request(inst, ref, l, 0, 0, kind, direction);
}
int chat_media_subscribe(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, unsigned flags, struct chat_media_listener l) {
    return media_request(inst, ref, l, flags, 1, 0, 0);
}
int chat_media_download(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, struct chat_media_listener l) {
    return media_request(inst, ref, l, CHAT_MEDIA_FETCH, 0, 0, 0);
}
int chat_media_opened(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref) {
    if (!inst || !CC(inst) || !CC(inst)->initialized || !media_valid(ref)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "Media opened invalid/stopped"); return -1;
    }
    return ref->generation ? dm_media_action(inst, ref->space, ref->message, ref->seq, 1, ref->generation) : 0;
}
void chat_media_changed(struct UTUN_INSTANCE* inst, const char* space, const uint8_t* message, uint64_t seq, enum chat_media_error failure) {
    if (!inst || !CC(inst) || !space) return;
    for (struct chat_media_watch* w = CC(inst)->media_watches; w; w = w->next) {
        if (!w->persistent || strcmp(w->ref.space, space) || (message && (seq != w->ref.seq || memcmp(w->ref.message, message, 32)))) continue;
        w->failure = failure;
        w->dirty = 1;
        if (!w->reading) uasync_timer_set(w->timer, 1);
    }
}
void chat_media_committed(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t message[32], const char* path) {
    for (struct chat_media_watch* w = CC(inst)->media_watches; w; w = w->next)
        if ((w->flags & CHAT_MEDIA_PIN) && !strcmp(w->ref.space, channel) && !memcmp(w->ref.message, message, 32))
            snprintf(w->pin, sizeof(w->pin), "%s", path);
}
void chat_media_evicted(struct UTUN_INSTANCE* inst, const char* path) {
    for (struct chat_media_watch* w = CC(inst)->media_watches; w; w = w->next) {
        if (w->last.state != CHAT_MEDIA_READY || strcmp(w->last.path, path)) continue;
        w->dirty = 1;
        if (!w->reading) uasync_timer_set(w->timer, 1);
    }
}
int chat_media_path_busy(struct UTUN_INSTANCE* inst, const char* path) {
    for (struct chat_media_watch* w = CC(inst) ? CC(inst)->media_watches : NULL; w; w = w->next)
        if (*w->pin && !strcmp(w->pin, path)) return 1;
    return 0;
}
void chat_media_stop(struct UTUN_INSTANCE* inst) {
    if (!inst || !CC(inst)) return;
    while (CC(inst)->media_watches) {
        struct chat_media_watch* w = CC(inst)->media_watches;
        struct chat_media_snapshot s = w->last;
        media_fail(&s, CHAT_MEDIA_STOPPED);
        w->persistent = 0; media_publish(w, s);
    }
}
