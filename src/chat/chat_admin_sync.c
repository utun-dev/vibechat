#include <limits.h>
#include <string.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>

#include "chat_admin_sync.h"
#include "chat_join.h"
#include "chat_log.h"
#include "chat_sync.h"
#include "group_policy.h"
#include "merkle_sync.h"
#include "member_sync.h"
#include "../group/admin_log_receive.h"
#include "../group/admin_state.h"
#include "../routing_layer/etcp_router.h"
#include "../routing_layer/route_crypto.h"
#include "../routing_layer/topo_group.h"
#include "../ntp_time.h"
#include "../transport_layer/etcp.h"
#include "../utun_instance.h"
#include "../../lib/db_async.h"
#include "../../lib/mem.h"

/* version:1, command:1, nonce:8, request:4. Все числа передаются в big endian. */
enum { VERSION = 2, HEADER = 14, HEAD_SIZE = 72, JOIN_PREFIX = 40, PAGE_SIZE = CHAT_JOIN_BODY_MAX - HEADER - JOIN_PREFIX,
    SYNC_LIMIT = 4, TIMEOUT_TB = 300000 };
enum { HEAD = 1, PROBE, PAGE, NOTICE, ACK, RESPONSE = 0x80, DENIED = 0xfe, STALE = 0xff };
enum { SERVE, COMPARE, APPLY, FINISH_JOIN };
_Static_assert(1 + HEADER + PAGE_SIZE <= ROUTER_SIGNED_ENCRYPTED_LIMIT, "Administrative journal page exceeds router limit");

struct sync_address {
    struct UTUN_INSTANCE* inst; /* Только uasync. */
    uint64_t registration, groups_generation, group_generation, group;
    uint8_t key[32], self[32], peer[32];
    char channel[65];
    struct chat_join_path path; /* Нулевая attempt у обычной сверки. */
    uint64_t join_attempt;      /* Исходная подписанная попытка, сохраняется при смене пути. */
};

struct sync_session {
    struct sync_session* next;
    struct sync_address address;
    uint64_t nonce;
    uint32_t request;
    uint8_t command, working, again, retried;
    void* timeout;
    struct admin_log_probe probe;
    struct admin_log_receive* receive;
    struct admin_log_head join;
    chat_admin_join_done_fn done;
    void* arg;
};

struct chat_admin_sync {
    uint64_t registration;
    struct sync_session* sessions;
    unsigned count;
};

struct sync_job {
    struct sync_address address;
    uint64_t nonce;
    uint32_t request;
    uint8_t kind, command;
    struct admin_log_head head, base, join;
    struct admin_log_cursor cursor;
    struct admin_log_probe probe;
    struct admin_log_receive* receive;
    size_t page_size;
    uint8_t* page;
    int changed, history_changed;
    struct group_policy_cache* access;
    struct member_sync_write_context writer;
    struct group_policy_update* admission;
};

static uint64_t read_number(const uint8_t* in, size_t bytes) {
    uint64_t value = 0;
    for (size_t i = 0; i < bytes; i++) value = (value << 8) | in[i];
    return value;
}

static void write_number(uint8_t* out, size_t bytes, uint64_t value) {
    for (size_t i = bytes; i; i--, value >>= 8) out[i - 1] = (uint8_t)value;
}

static void read_head(const uint8_t* in, struct admin_log_head* head) {
    head->seq = read_number(in, 8);
    memcpy(head->signature, in + 8, 64);
}

static void write_head(uint8_t* out, const struct admin_log_head* head) {
    write_number(out, 8, head->seq);
    memcpy(out + 8, head->signature, 64);
}

static int address_set(struct sync_address* address, struct UTUN_INSTANCE* inst, uint64_t id, const uint8_t peer[32],
    const struct chat_join_path* path, uint64_t attempt) {
    if (!inst->chat_admin_sync || !inst->topo_groups || !memcmp(peer, inst->my_ed25519_pubkey, 32)) return 0;
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, id);
    if (!group || group->stopping || group->group_type != TOPO_GROUP_TYPE_CHAT) return 0;
    const uint8_t* key = topo_group_wire_id(group);
    if (!key || (path ? !chat_sync_join_admin_allowed(inst, path, group->channel_id, attempt) :
        !topo_group_chat_key_allowed(inst, id, peer))) return 0;
    *address = (struct sync_address){.inst=inst,.registration=inst->chat_admin_sync->registration,.groups_generation=inst->group_generation,
        .group_generation=group->generation,.group=id,.join_attempt=attempt};
    if (path) address->path = *path;
    memcpy(address->key, key, 32);
    memcpy(address->self, inst->my_ed25519_pubkey, 32);
    memcpy(address->peer, peer, 32);
    memcpy(address->channel, group->channel_id, sizeof(address->channel));
    return 1;
}

static struct TOPO_GROUP* address_group(const struct sync_address* a) {
    struct UTUN_INSTANCE* inst = a->inst;
    if (!inst->chat_admin_sync || inst->destroying || inst->chat_admin_sync->registration != a->registration ||
        inst->group_generation != a->groups_generation || !inst->topo_groups) return NULL;
    struct TOPO_GROUP* group = topo_groups_find(inst->topo_groups, a->group);
    return group && !group->stopping && group->generation == a->group_generation ? group : NULL;
}

static int address_current(const struct sync_address* a) {
    struct UTUN_INSTANCE* inst = a->inst;
    return address_group(a) && (a->path.attempt ?
        chat_sync_join_admin_allowed(inst, &a->path, a->channel, a->join_attempt) : topo_group_chat_key_allowed(inst, a->group, a->peer));
}

static struct sync_session* session_find(struct chat_admin_sync* sync, uint64_t group, const uint8_t peer[32], uint64_t path) {
    for (struct sync_session* s = sync ? sync->sessions : NULL; s; s = s->next) {
        if (s->address.group == group && s->address.path.attempt == path && !memcmp(s->address.peer, peer, 32)) return s;
    }
    return NULL;
}

static void session_finish(struct sync_session* s, int rc);

static void session_free(struct sync_session* s) {
    struct UTUN_INSTANCE* inst = s->address.inst;
    struct chat_admin_sync* sync = inst->chat_admin_sync;
    struct sync_session** link = &sync->sessions;
    while (*link != s) link = &(*link)->next;
    *link = s->next;
    sync->count--;
    if (s->timeout) uasync_cancel_timeout(inst->ua, s->timeout);
    admin_log_receive_free(s->receive);
    u_free(s);
}

static void session_timeout(void* data) {
    struct sync_session* s = data;
    s->timeout = NULL;
    DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync timeout ch=%s peer=%s request=%u command=%u sql=%u",
        s->address.channel, sc_public_key_hex(s->address.peer, (char[65]){0}), s->request, s->command, s->working);
    session_finish(s, SQLITE_ABORT);
}

static int send_frame(const struct sync_address* a, unsigned command, uint64_t nonce, uint32_t request, const uint8_t* data, size_t size) {
    size_t prefix = a->path.attempt ? JOIN_PREFIX : 1;
    struct ll_entry* entry = ll_alloc_lldgram(prefix + HEADER + size);
    if (!entry) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin sync packet allocation failed ch=%s command=%u bytes=%zu", a->channel, command, size);
        return -1;
    }
    uint8_t* wire = entry->dgram + prefix;
    wire[0] = VERSION;
    wire[1] = (uint8_t)command;
    write_number(wire + 2, 8, nonce);
    write_number(wire + 10, 4, request);
    if (size) memcpy(wire + HEADER, data, size);
    entry->len = prefix + HEADER + size;
    int rc;
    if (a->path.attempt) {
        memcpy(entry->dgram, a->key, 32);
        write_number(entry->dgram + 32, 8, a->join_attempt);
        rc = chat_join_send(a->inst, &a->path, CS_MSG_JOIN_ADMIN, entry->dgram, entry->len);
        queue_dgram_free(entry); queue_entry_free(entry);
    } else {
        entry->dgram[0] = ETCP_RT_ID_ADMIN_LOG;
        rc = etcp_route_send_key(a->inst, a->group, a->peer, entry, 0, ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT);
    }
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync send failed ch=%s command=%u request=%u rc=%d", a->channel, command, request, rc);
    return rc;
}

/* SQL-worker получает только копии параметров и владеет незавершённым применением. */
static int sql_allowed(sqlite3* db, const struct sync_address* a) {
    const uint8_t* keys[] = {a->self, a->peer};
    const uint8_t zero[64] = {0};
    for (unsigned i = 0; i < 2; i++) {
        int rc = SQLITE_OK;
        enum ms_author_status status = member_sync_verify_author(db, a->channel, keys[i], &rc);
        if (status != MS_AUTHOR_ACTIVE) return status == MS_AUTHOR_ERROR ? rc : SQLITE_AUTH;
        struct admin_member_state member;
        rc = admin_state_member(db, a->key, keys[i], &member);
        if (rc) return rc;
        if (member.banned || (!member.active && memcmp(member.join, zero, 64))) return SQLITE_AUTH;
    }
    return SQLITE_OK;
}

static int serve(sqlite3* db, struct sync_job* job) {
    if (job->command == HEAD) return admin_log_head(db, job->address.key, &job->head);
    if (job->command == PAGE) {
        struct admin_log_cursor next;
        return admin_log_page(db, job->address.key, &job->head, job->cursor, job->page, &job->page_size, &next);
    }
    struct admin_log_head pinned;
    uint64_t boundary;
    int rc = admin_log_position(db, job->address.key, job->head.seq, &pinned, &boundary);
    if (rc == SQLITE_NOTFOUND || (!rc && (boundary != pinned.seq || memcmp(pinned.signature, job->head.signature, 64)))) return SQLITE_BUSY;
    if (rc) return rc;
    return admin_log_position(db, job->address.key, job->cursor.seq, &job->head, &boundary);
}

static int confirm_join(sqlite3* db, const struct sync_address* a, int confirmed) {
    uint8_t attempt[8];
    write_number(attempt, sizeof(attempt), a->join_attempt);
    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "UPDATE chat_join_recovery SET admin_confirmed=?4 WHERE channel=?1 AND inviter=?2 AND admin_attempt=?3",
        -1, &stmt, NULL);
    if (!rc) rc = sqlite3_bind_text(stmt, 1, a->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 2, a->peer, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(stmt, 3, attempt, sizeof(attempt), SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_int(stmt, 4, confirmed);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) rc = sqlite3_changes(db) == 1 ? SQLITE_OK : SQLITE_ABORT;
    int final = sqlite3_finalize(stmt);
    if (!rc) rc = final;
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN confirmation row unavailable ch=%s attempt=%016llx rc=%d",
        a->channel, (unsigned long long)a->join_attempt, rc);
    return rc;
}

static int work(sqlite3* db, void* data) {
    struct sync_job* job = data;
    const struct sync_address* a = &job->address;
    int rc;
    if (!a->path.attempt) {
        rc = sql_allowed(db, a);
        if (rc) return rc;
    } else if (job->kind == SERVE) {
        struct admin_member_state inviter;
        rc = admin_state_member(db, a->key, a->self, &inviter);
        if (rc) return rc;
        if (!inviter.active || inviter.banned) return SQLITE_AUTH;
        rc = admin_state_join_read(db, a->key, a->self, a->peer, a->join_attempt, &job->join);
        if (rc) return rc;
        if (job->command == ACK) {
            if (job->head.seq != job->join.seq || memcmp(job->head.signature, job->join.signature, 64)) return SQLITE_AUTH;
            return chat_join_publish_write(db, &job->writer, a->channel, a->peer, job->join.signature, &job->admission, &job->changed);
        }
        if (job->command != HEAD && job->head.seq < job->join.seq) return SQLITE_AUTH;
    }
    if (job->kind == SERVE) return serve(db, job);
    if (job->kind == FINISH_JOIN) {
        struct admin_log_head current;
        rc = admin_state_join_read(db, a->key, a->peer, a->self, a->join_attempt, &current);
        if (rc) return rc;
        if (current.seq != job->join.seq || memcmp(current.signature, job->join.signature, 64)) return SQLITE_AUTH;
        rc = confirm_join(db, a, 1);
        if (!rc) rc = -chat_log_resume_after_join(db, a->channel, &job->history_changed);
        if (!rc) rc = -group_policy_project(db, job->writer.self, a->channel, &job->admission);
        if (!rc) job->access = group_policy_update_take_snapshot(job->admission);
        sqlite3_stmt* stmt = NULL;
        if (!rc) rc = sqlite3_prepare_v2(db, "DELETE FROM group_leave_outbox WHERE group_id=?1 AND episode<>?2", -1, &stmt, NULL);
        if (!rc) rc = sqlite3_bind_blob(stmt, 1, a->key, 32, SQLITE_STATIC);
        if (!rc) rc = sqlite3_bind_blob(stmt, 2, current.signature, 64, SQLITE_STATIC);
        if (!rc) rc = sqlite3_step(stmt);
        int final = sqlite3_finalize(stmt);
        return rc == SQLITE_DONE ? final : rc;
    }
    if (job->kind == APPLY) {
        rc = a->path.attempt ? admin_log_receive_join(db, job->receive, a->peer, a->self, a->join_attempt, &job->join, &job->changed) :
            admin_log_receive_commit(db, job->receive, &job->changed);
        int replayed = 0;
        if (!rc) rc = admin_state_replay(db, a->key, a->self, job->writer.private_key, job->writer.now, &replayed);
        job->changed |= replayed;
        if (!rc && replayed && a->path.attempt) {
            struct admin_log_head current;
            rc = admin_state_join_read(db, a->key, a->peer, a->self, a->join_attempt, &current);
            if (!rc && (current.seq != job->join.seq || memcmp(current.signature, job->join.signature, 64))) rc = SQLITE_AUTH;
        }
        if (!rc && a->path.attempt) rc = confirm_join(db, a, 0);
        if (!rc && !a->path.attempt && job->changed) {
            struct admin_member_state self;
            rc = admin_state_member(db, a->key, a->self, &self);
            if (!rc && self.active && !self.banned) {
                rc = -chat_log_apply_admin(db, a->channel, &job->history_changed);
                if (!rc) rc = -group_policy_project(db, job->writer.self, a->channel, &job->admission);
                if (!rc) job->access = group_policy_update_take_snapshot(job->admission);
            } else if (!rc) rc = group_policy_snapshot_read(db, a->channel, &job->access);
        }
        if (!rc && a->path.attempt) rc = group_policy_snapshot_read(db, a->channel, &job->access);
        return rc;
    }

    const uint8_t* key = job->address.key;
    rc = job->command == HEAD ? admin_log_probe_begin(db, key, &job->head, &job->probe) :
        admin_log_probe_reply(db, key, &job->probe, &job->head);
    if (rc || job->probe.query || job->probe.same == job->probe.remote.seq) return rc;
    uint64_t boundary;
    return admin_log_position(db, key, job->probe.common, &job->base, &boundary);
}

static struct sync_session* job_session(const struct sync_job* job) {
    const struct sync_address* a = &job->address;
    struct sync_session* s = session_find(a->inst->chat_admin_sync, a->group, a->peer, a->path.attempt);
    return s && s->nonce == job->nonce && s->request == job->request ? s : NULL;
}

static int guard(void* data) {
    struct sync_job* job = data;
    return address_current(&job->address) && (job->kind == SERVE || job_session(job));
}

static void cleanup(void* data) {
    struct sync_job* job = data;
    admin_log_receive_free(job->receive);
    group_policy_snapshot_free(job->access);
    group_policy_discard(job->admission);
    OPENSSL_cleanse(job->writer.private_key, sizeof(job->writer.private_key));
    u_free(job->page);
    u_free(job);
}

static void ask(struct sync_session* s, unsigned command, const uint8_t* data, size_t size) {
    if (s->timeout) uasync_cancel_timeout(s->address.inst->ua, s->timeout);
    s->timeout = uasync_set_timeout(s->address.inst->ua, TIMEOUT_TB, s, session_timeout, "admin_sync");
    if (!s->timeout) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin sync timer allocation failed ch=%s", s->address.channel);
        session_finish(s, SQLITE_NOMEM);
        return;
    }
    s->command = (uint8_t)command;
    s->working = 0;
    if (send_frame(&s->address, command, s->nonce, ++s->request, data, size)) session_finish(s, SQLITE_IOERR);
}

static void session_finish(struct sync_session* s, int rc) {
    if (rc == SQLITE_BUSY && !s->retried && address_current(&s->address)) {
        s->retried = 1;
        s->again = 0;
        admin_log_receive_free(s->receive);
        s->receive = NULL;
        ask(s, HEAD, NULL, 0);
        return;
    }
    struct sync_address a = s->address;
    int again = s->again && address_current(&a);
    chat_admin_join_done_fn done = s->done;
    void* arg = s->arg;
    session_free(s);
    if (done) done(arg, a.channel, rc);
    else if (again) chat_admin_sync_peer_ready(a.inst, a.group, a.peer);
}

static void ask_page(struct sync_session* s, struct admin_log_cursor cursor) {
    uint8_t body[HEAD_SIZE + 12];
    write_head(body, &s->probe.remote);
    write_number(body + HEAD_SIZE, 8, cursor.seq);
    write_number(body + HEAD_SIZE + 8, 4, cursor.offset);
    ask(s, PAGE, body, sizeof(body));
}

static void submit(struct sync_job* job);
static struct sync_job* job_new(const struct sync_address* a, uint8_t kind, uint8_t command, uint64_t nonce, uint32_t request);

static void apply_tail(struct sync_session* s) {
    struct sync_job* job = job_new(&s->address, APPLY, PAGE, s->nonce, s->request);
    if (!job) { session_finish(s, SQLITE_NOMEM); return; }
    job->receive = s->receive;
    job->join = s->join;
    job->head = s->probe.remote;
    s->receive = NULL;
    s->working = 1;
    submit(job);
}

static void compare_done(struct sync_session* s, const struct sync_job* job) {
    s->probe = job->probe;
    if (s->probe.query) {
        uint8_t body[HEAD_SIZE + 8];
        write_head(body, &s->probe.remote);
        write_number(body + HEAD_SIZE, 8, s->probe.query);
        ask(s, PROBE, body, sizeof(body));
    } else if (s->probe.same == s->probe.remote.seq && !s->address.path.attempt) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin sync current ch=%s local=%llu remote=%llu requests=%u", s->address.channel,
            (unsigned long long)s->probe.local.seq, (unsigned long long)s->probe.remote.seq, s->request);
        if (s->probe.local.seq > s->probe.remote.seq) send_frame(&s->address, NOTICE, 1, 1, NULL, 0);
        session_finish(s, 0);
    } else {
        const struct admin_log_head* base = s->probe.same == s->probe.remote.seq ? &s->probe.remote : &job->base;
        int rc = admin_log_receive_begin(s->address.key, base, &s->probe.remote, &s->receive);
        if (rc) { session_finish(s, rc); return; }
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin sync fetch ch=%s base=%llu tip=%llu requests=%u", s->address.channel,
            (unsigned long long)base->seq, (unsigned long long)s->probe.remote.seq, s->request);
        if (base->seq == s->probe.remote.seq) apply_tail(s);
        else ask_page(s, (struct admin_log_cursor){.seq=base->seq + 1});
    }
}

static void complete(void* data, const struct db_async_result* result) {
    struct sync_job* job = data;
    const struct sync_address* a = &job->address;
    if (job->kind == SERVE) {
        if (!address_current(a)) return;
        if (result->status) {
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync refuse ch=%s command=%u request=%u status=%d sqlite=%d %s", a->channel,
                job->command, job->request, result->status, result->sqlite_code, result->message);
            if (result->sqlite_code == SQLITE_BUSY) send_frame(a, STALE, job->nonce, job->request, NULL, 0);
            else if (a->path.attempt && result->sqlite_code == SQLITE_AUTH) send_frame(a, DENIED, job->nonce, job->request, NULL, 0);
            return;
        }
        if (job->command == ACK) {
            if (job->admission) {
                struct group_policy_update* admission = job->admission; job->admission = NULL;
                group_policy_publish(a->inst, admission);
            }
            if (address_current(a) && job->changed) member_sync_record_committed(a->inst, a->channel, a->peer, (unsigned)job->changed);
            if (address_current(a)) send_frame(a, ACK | RESPONSE, job->nonce, job->request, NULL, 0);
            if (address_current(a) && !chat_sync_join_source_confirmed(a->inst, a->group, a->join_attempt) && job->changed) {
                uint8_t x[32];
                if (sc_identity_public_x("confirmed JOIN", a->peer, x) == SC_OK) chat_sync_join_result(a->inst, 0, a->group, x, CHAT_JOIN_OK);
            }
        } else if (job->command == PAGE) send_frame(a, PAGE | RESPONSE, job->nonce, job->request, job->page, job->page_size);
        else {
            uint8_t body[2 * HEAD_SIZE];
            write_head(body, &job->head);
            size_t size = HEAD_SIZE;
            if (a->path.attempt && job->command == HEAD) { write_head(body + HEAD_SIZE, &job->join); size += HEAD_SIZE; }
            send_frame(a, job->command | RESPONSE, job->nonce, job->request, body, size);
        }
        return;
    }

    struct sync_session* s = job_session(job);
    /* Потеря маршрута отменяет обмен. Уже принятая WRITE меняет допуск всей группы. */
    if (!result->status && job->kind == APPLY && !a->path.attempt && address_group(a)) {
        DEBUG_INFO(DEBUG_CATEGORY_GROUP, "admin sync committed ch=%s peer=%s tip=%llu applied=%d session=%d", a->channel,
            sc_public_key_hex(a->peer, (char[65]){0}), (unsigned long long)job->head.seq, job->changed, !!s);
        if (job->access) { group_policy_snapshot_publish(a->inst, job->access); job->access = NULL; }
        if (s) {
            if (!job->changed && address_current(a)) send_frame(a, NOTICE, 1, 1, NULL, 0);
            session_finish(s, 0);
        }
        struct TOPO_GROUP* group = job->changed ? address_group(a) : NULL;
        if (group) {
            if (job->history_changed) chat_log_publish(a->inst, a->channel);
            topo_group_revalidate_members(group);
            if (!address_group(a)) return;
            merkle_sync_revalidate_peers(a->inst, MT_DATA_MEMBERS, a->channel);
            merkle_sync_revalidate_peers(a->inst, MT_DATA_MEMBER_ADMIN, a->channel);
            chat_admin_sync_changed(a->inst, a->group);
        }
        return;
    }
    if (!s) return;
    if (result->status || !address_current(a)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync stopped ch=%s peer=%s command=%u phase=%u status=%d sqlite=%d %s", a->channel,
            sc_public_key_hex(a->peer, (char[65]){0}), job->command, job->kind, result->status, result->sqlite_code, result->message);
        session_finish(s, result->sqlite_code ? result->sqlite_code : SQLITE_ABORT);
    } else if (job->kind == FINISH_JOIN) {
        DEBUG_INFO(DEBUG_CATEGORY_GROUP, "admin JOIN acknowledged ch=%s attempt=%016llx seq=%llu", a->channel,
            (unsigned long long)a->join_attempt, (unsigned long long)job->join.seq);
        if (job->access) { group_policy_snapshot_publish(a->inst, job->access); job->access = NULL; }
        session_finish(s, SQLITE_OK);
        if (job->history_changed && address_group(a)) chat_log_publish(a->inst, a->channel);
    } else if (job->kind == APPLY) {
        DEBUG_INFO(DEBUG_CATEGORY_GROUP, "admin sync finished ch=%s peer=%s tip=%llu requests=%u applied=%d", a->channel,
            sc_public_key_hex(a->peer, (char[65]){0}), (unsigned long long)s->probe.remote.seq, s->request, job->changed);
        if (job->access) { group_policy_snapshot_publish(a->inst, job->access); job->access = NULL; }
        uint8_t body[HEAD_SIZE];
        write_head(body, &s->join);
        ask(s, ACK, body, sizeof(body));
    } else compare_done(s, job);
}

static void submit(struct sync_job* job) {
    struct UTUN_INSTANCE* inst = job->address.inst;
    int write = job->kind == APPLY || job->kind == FINISH_JOIN || job->command == ACK;
    if (db_async_can_write(inst->db_worker)) {
        db_async_run(inst->db_worker, &(struct db_async_task){.name="admin-sync", .mode=write ? DB_ASYNC_WRITE : DB_ASYNC_READ,
            .work=work, .data=job, .guard=guard, .done=complete, .cleanup=cleanup});
        return;
    }

    /* In-memory fixture: та же граница снимка, единственный владелец SQLite. */
    sqlite3* db = inst->topo_sqlite_db;
    struct db_async_result result = {0};
    int rc = db && sqlite3_get_autocommit(db) && guard(job) ? sqlite3_exec(db, write ? "BEGIN IMMEDIATE" : "BEGIN", NULL, NULL, NULL) :
        SQLITE_MISUSE;
    if (!rc) {
        rc = work(db, job);
        if (!rc) rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
        if (rc && !sqlite3_get_autocommit(db) && sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL)) {
            DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin sync rollback failed ch=%s rc=%d", job->address.channel, rc);
            utun_instance_stop(inst);
        }
    }
    if (rc) { result.status = DB_ASYNC_SQL; result.sqlite_code = rc; }
    complete(job, &result);
    cleanup(job);
}

static struct sync_job* job_new(const struct sync_address* a, uint8_t kind, uint8_t command, uint64_t nonce, uint32_t request) {
    struct sync_job* job = u_calloc(1, sizeof(*job));
    if (!job) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin sync job allocation failed ch=%s phase=%u command=%u", a->channel, kind, command);
        return NULL;
    }
    job->address = *a;
    job->kind = kind;
    job->command = command;
    job->nonce = nonce;
    job->request = request;
    if (kind == APPLY) {
        job->writer.now = ntp_time_get_us(a->inst);
        memcpy(job->writer.private_key, a->inst->my_ed25519_privkey, 32);
    }
    return job;
}

static void receive_request(const struct sync_address* a, uint8_t cmd, uint64_t nonce, uint32_t request, const uint8_t* body, size_t size) {
    size_t expected = cmd == HEAD ? 0 : cmd == ACK ? HEAD_SIZE : cmd == PROBE ? HEAD_SIZE + 8 : HEAD_SIZE + 12;
    if (size != expected) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync request length ch=%s command=%u got=%zu expected=%zu", a->channel, cmd, size, expected);
        return;
    }
    struct sync_job* job = job_new(a, SERVE, cmd, nonce, request);
    if (!job) return;
    if (cmd == ACK) {
        read_head(body, &job->head);
        struct UTUN_INSTANCE* inst = a->inst;
        job->writer.self = inst->node_id;
        job->writer.now = ntp_time_get_us(inst);
        memcpy(job->writer.public_key, inst->my_ed25519_pubkey, 32);
        memcpy(job->writer.private_key, inst->my_ed25519_privkey, 32);
    } else if (cmd != HEAD) {
        read_head(body, &job->head);
        job->cursor.seq = read_number(body + HEAD_SIZE, 8);
        if (!job->cursor.seq || job->cursor.seq > job->head.seq || job->head.seq > INT64_MAX) {
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync request cursor outside head ch=%s command=%u", a->channel, cmd);
            cleanup(job);
            return;
        }
    }
    if (cmd == PAGE) {
        job->cursor.offset = (uint32_t)read_number(body + HEAD_SIZE + 8, 4);
        job->page_size = PAGE_SIZE;
        job->page = u_malloc(job->page_size);
        if (!job->page) {
            DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin sync page allocation failed ch=%s", a->channel);
            cleanup(job);
            return;
        }
    }
    submit(job);
}

static void receive_response(struct sync_session* s, uint8_t cmd, const uint8_t* body, size_t size) {
    if (cmd == DENIED && s->address.path.attempt && !size) { session_finish(s, SQLITE_AUTH); return; }
    if (cmd == STALE && !size) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin sync pinned branch changed ch=%s request=%u", s->address.channel, s->request);
        session_finish(s, SQLITE_BUSY);
        return;
    }
    size_t expected = s->command == ACK ? 0 : s->command == HEAD && s->address.path.attempt ? 2 * HEAD_SIZE : HEAD_SIZE;
    if (cmd != (s->command | RESPONSE) || (s->command == PAGE ? !size || size > PAGE_SIZE : size != expected)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync bad response ch=%s command=%u expected=%u bytes=%zu", s->address.channel, cmd,
            s->command | RESPONSE, size);
        session_finish(s, SQLITE_MISMATCH);
        return;
    }
    if (s->command == PAGE) {
        struct admin_log_cursor next;
        int rc = admin_log_receive_page(s->receive, body, size, &next);
        if (rc) { session_finish(s, rc); return; }
        if (next.seq <= s->probe.remote.seq) ask_page(s, next);
        else apply_tail(s);
        return;
    }
    if (s->command == ACK) {
        struct sync_job* job = job_new(&s->address, FINISH_JOIN, ACK, s->nonce, s->request);
        if (!job) { session_finish(s, SQLITE_NOMEM); return; }
        job->join = s->join;
        s->working = 1;
        submit(job);
        return;
    }

    if (expected == 2 * HEAD_SIZE) {
        read_head(body + HEAD_SIZE, &s->join);
        if (!s->join.seq || s->join.seq > read_number(body, 8) || !memcmp(s->join.signature, (const uint8_t[64]){0}, 64)) {
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN invalid receipt ch=%s request=%u", s->address.channel, s->request);
            session_finish(s, SQLITE_MISMATCH);
            return;
        }
    }
    struct sync_job* job = job_new(&s->address, COMPARE, s->command, s->nonce, s->request);
    if (!job) { session_finish(s, SQLITE_NOMEM); return; }
    read_head(body, &job->head);
    job->probe = s->probe;
    s->working = 1;
    submit(job);
}

static void receive_frame(const struct sync_address* a, const uint8_t* payload, size_t size) {
    if (size < HEADER || payload[0] != VERSION || !read_number(payload + 2, 8) || !read_number(payload + 10, 4)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync invalid frame group=%llu bytes=%zu", (unsigned long long)a->group, size);
        return;
    }
    struct UTUN_INSTANCE* inst = a->inst;
    struct sync_session* s = session_find(inst->chat_admin_sync, a->group, a->peer, a->path.attempt);
    uint8_t cmd = payload[1];
    uint64_t nonce = read_number(payload + 2, 8);
    uint32_t request = (uint32_t)read_number(payload + 10, 4);
    if (((cmd >= HEAD && cmd <= PAGE) || (cmd == ACK && a->path.attempt)) &&
        (!a->path.attempt || !memcmp(a->self, a->path.inviter, 32)))
        receive_request(a, cmd, nonce, request, payload + HEADER, size - HEADER);
    else if (cmd == NOTICE && size == HEADER && !a->path.attempt) {
        if (s) s->again = 1;
        else chat_admin_sync_peer_ready(inst, a->group, a->peer);
    } else if (cmd & RESPONSE) {
        if (s && s->nonce == nonce && s->request == request && !s->working && address_current(&s->address) &&
            s->address.join_attempt == a->join_attempt) receive_response(s, cmd, payload + HEADER, size - HEADER);
    } else DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync unexpected command group=%llu command=%u", (unsigned long long)a->group, cmd);
}

static void receive(struct ETCP_CONN* conn, struct ll_entry* entry) {
    const uint8_t* wire = entry ? entry->dgram : NULL;
    if (conn && wire && entry->len >= ROUTER_SVC_HDR_SIZE) {
        struct UTUN_INSTANCE* inst = conn->instance;
        const uint8_t* peer = wire + ROUTER_SVC_SRC_ED_OFF;
        uint64_t group;
        memcpy(&group, wire + ROUTER_SVC_GROUP_OFF, sizeof(group));
        size_t size = entry->len - ROUTER_SVC_HDR_SIZE;
        const uint8_t* payload = wire + ROUTER_SVC_PAYLOAD_OFF;
        struct sync_address a;
        if (!size) chat_admin_sync_peer_down(inst, group, peer);
        else if (address_set(&a, inst, group, peer, NULL, 0)) receive_frame(&a, payload, size);
        else DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync frame after admission closed group=%llu", (unsigned long long)group);
    } else DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin sync router delivered short packet");
    if (entry) { queue_dgram_free(entry); queue_entry_free(entry); }
}

static int session_start(const struct sync_address* a, chat_admin_join_done_fn done, void* arg) {
    struct chat_admin_sync* sync = a->inst->chat_admin_sync;
    if (sync->count == SYNC_LIMIT || session_find(sync, a->group, a->peer, a->path.attempt)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin sync at concurrency limit or already active ch=%s pending=%u", a->channel, sync->count);
        return -1;
    }
    struct sync_session* s = u_calloc(1, sizeof(*s));
    if (!s || RAND_bytes((uint8_t*)&s->nonce, sizeof(s->nonce)) != 1 || !s->nonce) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin sync could not allocate session/nonce ch=%s", a->channel);
        u_free(s);
        return -1;
    }
    s->address = *a;
    s->done = done;
    s->arg = arg;
    s->next = sync->sessions;
    sync->sessions = s;
    sync->count++;
    ask(s, HEAD, NULL, 0);
    return 0;
}

void chat_admin_sync_peer_ready(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]) {
    struct sync_address a;
    if (!inst->destroying && address_set(&a, inst, group, peer, NULL, 0) &&
        etcp_router_group_peer_ready(inst, group, peer, ETCP_RT_ID_ADMIN_LOG)) session_start(&a, NULL, NULL);
}

void chat_admin_sync_peer_down(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]) {
    struct sync_session* s = session_find(inst->chat_admin_sync, group, peer, 0);
    if (s) session_free(s);
}

void chat_admin_sync_changed(struct UTUN_INSTANCE* inst, uint64_t group_id) {
    struct TOPO_GROUP* group = inst->chat_admin_sync && inst->topo_groups ? topo_groups_find(inst->topo_groups, group_id) : NULL;
    for (struct ll_entry* e = group && !group->stopping && group->senders_list ? group->senders_list->head : NULL; e; e = e->next) {
        struct TOPO_GROUP_CONN_ITEM* item = (struct TOPO_GROUP_CONN_ITEM*)e->data;
        struct sync_address a;
        if (item->conn && topo_group_connection_ready(group, item->conn) &&
            address_set(&a, inst, group_id, item->conn->peer_ed25519_pubkey, NULL, 0))
            send_frame(&a, NOTICE, 1, 1, NULL, 0);
    }
}

int chat_admin_sync_join_start(struct UTUN_INSTANCE* inst, uint64_t group, const struct chat_join_path* path, uint64_t attempt,
    chat_admin_join_done_fn done, void* arg) {
    struct sync_address a;
    if (!path || !done || !path->attempt || !address_set(&a, inst, group, path->inviter, path, attempt)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN sync route unavailable group=%llu", (unsigned long long)group);
        return -1;
    }
    return session_start(&a, done, arg);
}

void chat_admin_sync_join_cancel(struct UTUN_INSTANCE* inst, const struct chat_join_path* path) {
    struct chat_admin_sync* sync = inst->chat_admin_sync;
    if (!sync || !path || !path->attempt) return;
    for (struct sync_session* s = sync->sessions; s; s = s->next) {
        if (s->address.path.attempt == path->attempt && !memcmp(s->address.path.inviter, path->inviter, 32)) { session_free(s); return; }
    }
}

void chat_admin_sync_join_receive(struct UTUN_INSTANCE* inst, const struct chat_join_path* path, const uint8_t* data, size_t size) {
    struct sync_address a;
    struct TOPO_GROUP* group = path && data && size >= JOIN_PREFIX + HEADER ? topo_groups_find_wire(inst->topo_groups, data) : NULL;
    const uint8_t* peer = !path ? NULL : !memcmp(inst->my_ed25519_pubkey, path->inviter, 32) ? path->guest : path->inviter;
    if (!group || !address_set(&a, inst, group->group_id, peer, path, read_number(data + 32, 8))) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN sync refused route attempt=%016llx bytes=%zu",
            (unsigned long long)(path ? path->attempt : 0), size);
        return;
    }
    receive_frame(&a, data + JOIN_PREFIX, size - JOIN_PREFIX);
}

int chat_admin_sync_init(struct UTUN_INSTANCE* inst) {
    struct chat_admin_sync* sync = u_calloc(1, sizeof(*sync));
    if (!sync || RAND_bytes((uint8_t*)&sync->registration, sizeof(sync->registration)) != 1 || !sync->registration) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin sync could not allocate service/registration");
        u_free(sync);
        return -1;
    }
    if (etcp_router_bind(inst, ETCP_RT_ID_ADMIN_LOG, receive)) { u_free(sync); return -1; }
    inst->chat_admin_sync = sync;
    if (etcp_router_require_crypto(inst, ETCP_RT_ID_ADMIN_LOG, ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED) ||
        etcp_router_set_authorize(inst, ETCP_RT_ID_ADMIN_LOG, topo_group_chat_key_allowed)) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin sync could not configure router policy");
        chat_admin_sync_destroy(inst);
        return -1;
    }
    DEBUG_INFO(DEBUG_CATEGORY_GROUP, "admin sync registered");
    return 0;
}

void chat_admin_sync_destroy(struct UTUN_INSTANCE* inst) {
    struct chat_admin_sync* sync = inst->chat_admin_sync;
    if (!sync) return;
    while (sync->sessions) session_free(sync->sessions);
    inst->chat_admin_sync = NULL;
    etcp_router_unbind(inst, ETCP_RT_ID_ADMIN_LOG);
    u_free(sync);
}
