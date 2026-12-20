/*
 * chat_admin.c — передача канального приватного ключа (прав админа) другому узлу
 *
 * Владелец канала передаёт оба ключа (ed25519_privkey + x25519_privkey) выбранному
 * мемберу через etcp_router с ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT.
 * Получатель верифицирует ключи (вывод pubkey == сохранённые pubkey канала) и импортирует.
 */

#include "chat_admin.h"
#include "chat_admin_sync.h"
#include "chat_core_priv.h"
#include "chat_event.h"
#include "chat_recovery.h"
#include "chat_log.h"
#include "group_policy.h"
#include "member_sync.h"
#include "merkle_sync.h"

#include "../utun_instance.h"
#include "../routing_layer/topo_node_sqlite.h"
#include "../routing_layer/topo_group.h"
#include "../routing_layer/etcp_router.h"
#include "../routing_layer/route_crypto.h"
#include "../transport_layer/etcp_api.h"
#include "../transport_layer/etcp.h"
#include "../transport_layer/secure_channel.h"
#include "../ntp_time.h"
#include "../group/admin_state.h"
#include "../group/member_log.h"
#include "../../lib/mem.h"
#include "../../lib/ll_queue.h"
#include "../../lib/debug_config.h"
#include "../../lib/json_flat.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <openssl/crypto.h>

#define CA_ID "chat_admin"
static void admin_key_recv_cb(struct ETCP_CONN* conn, struct ll_entry* entry);

static int editor_identity(sqlite3* db, const char* channel, uint8_t group[32], uint8_t self[32], int* root, int* joining) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT c.ed25519_pubkey,i.ed25519_pubkey,length(c.ed25519_privkey)=32,"
        " EXISTS(SELECT 1 FROM chat_join_recovery j WHERE j.channel=c.channel_id AND j.admin_confirmed=0)"
        " FROM channels c JOIN local_identity i ON i.id=1 WHERE c.channel_id=? AND c.group_type='chat'", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        if (sqlite3_column_bytes(st, 0) != 32 || sqlite3_column_bytes(st, 1) != 32) rc = SQLITE_CORRUPT;
        else {
            memcpy(group, sqlite3_column_blob(st, 0), 32);
            memcpy(self, sqlite3_column_blob(st, 1), 32);
            *root = sqlite3_column_int(st, 2);
            *joining = sqlite3_column_int(st, 3);
            rc = SQLITE_OK;
        }
    } else if (rc == SQLITE_DONE) rc = SQLITE_NOTFOUND;
    int end = sqlite3_finalize(st);
    return rc ? rc : end;
}

static int moderation_access(sqlite3* db, const char* channel, uint8_t group[32], uint8_t self[32], int* root, unsigned* rights) {
    int joining;
    *rights = 0;
    int rc = editor_identity(db, channel, group, self, root, &joining);
    if (rc || joining) return rc;
    struct admin_member_state member;
    rc = admin_state_member(db, group, self, &member);
    if (!rc && member.active && !member.banned)
        *rights = (*root ? ADMIN_RIGHT_ALL : admin_state_member_rights(&member)) & (ADMIN_RIGHT_EDIT_MESSAGE | ADMIN_RIGHT_DELETE_MESSAGE);
    return rc;
}

int chat_admin_moderation_read(sqlite3* db, const char* channel, unsigned* rights) {
    uint8_t group[32], self[32];
    int root;
    int rc = !db || !chat_channel_valid(channel) || !rights ? SQLITE_MISUSE : moderation_access(db, channel, group, self, &root, rights);
    if (rc && rc != SQLITE_NOTFOUND) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT moderation permissions unavailable ch=%s rc=%d", channel ? channel : "-", rc);
    return rc;
}

int chat_admin_post_access_read(sqlite3* db, const char* channel, enum chat_post_access* access) {
    if (!db || !chat_channel_valid(channel) || !access) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT post permission requires a database and channel"); return SQLITE_MISUSE;
    }
    *access = CHAT_POST_UNAVAILABLE;
    uint8_t group[32], self[32], grant[32];
    int root, joining, code = SQLITE_OK;
    int rc = editor_identity(db, channel, group, self, &root, &joining);
    if (rc == SQLITE_NOTFOUND) { *access = CHAT_POST_NOT_MEMBER; return SQLITE_OK; }
    if (rc) goto failed;
    if (joining) { *access = CHAT_POST_JOINING; return SQLITE_OK; }
    uint64_t local_id;
    int found = topo_node_sqlite_member_local_id(db, channel, self, 1, &local_id, &code);
    if (found == TOPO_SQLITE_LOOKUP_MISSING) { *access = CHAT_POST_NOT_MEMBER; return SQLITE_OK; }
    if (found) { rc = code ? code : SQLITE_ERROR; goto failed; }
    struct admin_member_state member;
    rc = admin_state_member(db, group, self, &member);
    if (rc) goto failed;
    if (!member.active || member.banned) { *access = CHAT_POST_NOT_MEMBER; return SQLITE_OK; }
    rc = admin_state_chat_grant(db, channel, self, ADMIN_CHAT_WRITE, grant);
    if (rc == SQLITE_AUTH) {
        unsigned flags = 0;
        rc = admin_state_policy(db, group, &flags);
        if (rc) goto failed;
        *access = !member.verified && (flags & ADMIN_POLICY_VERIFIED_WRITE) ? CHAT_POST_VERIFIED_ONLY : CHAT_POST_DENIED;
        return SQLITE_OK;
    }
    if (rc) goto failed;
    rc = chat_recovery_write_allowed(db, channel, self);
    if (rc == SQLITE_BUSY_RECOVERY) { *access = CHAT_POST_SYNCING; return SQLITE_OK; }
    if (rc == SQLITE_BUSY) { *access = CHAT_POST_REVIEW; return SQLITE_OK; }
    if (rc == SQLITE_AUTH) { *access = CHAT_POST_CONFLICT; return SQLITE_OK; }
    if (rc) goto failed;
    *access = CHAT_POST_ALLOWED;
    return SQLITE_OK;
failed:
    DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT post permission read failed ch=%s rc=%d", channel, rc);
    return rc;
}

static int moderation_target(sqlite3* db, const struct chat_msg_submit* request, const uint8_t group[32], const char* replacement, int* unchanged) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT revision,json_extract(data,'$.ct'),json_extract(data,'$.d'),"
        " CASE WHEN ?4 IS NOT NULL THEN length(CAST(json_set(data,'$.d',?4) AS BLOB)) END"
        " FROM chat_messages WHERE group_id=?1 AND message_id=?2 AND author_ed=?3 AND hidden=0", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, group, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, request->message_id, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 3, request->moderation_author, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 4, replacement, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const void* revision = sqlite3_column_blob(st, 0);
        if (!revision || sqlite3_column_bytes(st, 0) != 32) rc = SQLITE_CORRUPT;
        else if (memcmp(revision, request->expected_revision, 32)) {
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT moderation outdated revision ch=%s id=%s", request->channel_id,
                sc_public_key_hex(request->message_id, (char[65]){0}));
            rc = SQLITE_BUSY;
        }
        else if (!replacement) rc = SQLITE_OK;
        else {
            const char* type = (const char*)sqlite3_column_text(st, 1);
            const char* text = (const char*)sqlite3_column_text(st, 2);
            if (!type || (strcmp(type, "text") && strcmp(type, "text/plain"))) rc = SQLITE_MISMATCH;
            else if (sqlite3_column_int(st, 3) > DB_SYNC_MESSAGE_MAX) rc = SQLITE_TOOBIG;
            else { *unchanged = text && !strcmp(text, replacement); rc = SQLITE_OK; }
        }
    } else if (rc == SQLITE_DONE) rc = SQLITE_NOTFOUND;
    int final = sqlite3_finalize(st);
    return rc ? rc : final;
}

int chat_admin_message_write(sqlite3* db, const struct chat_msg_submit* request, const uint8_t actor[32],
    const uint8_t actor_seed[32], uint64_t timestamp, int* journal_changed, int* history_changed) {
    uint8_t group[32], self[32], seed[32] = {0};
    int root = 0, unchanged = 0;
    unsigned rights;
    const char* channel = request->channel_id;
    const char* text = request->delete_message ? NULL : (const char*)request->data;
    int rc = moderation_access(db, channel, group, self, &root, &rights);
    unsigned needed = request->delete_message ? ADMIN_RIGHT_DELETE_MESSAGE : ADMIN_RIGHT_EDIT_MESSAGE;
    if (!rc && (!(rights & needed) || memcmp(self, actor, 32) || !memcmp(self, request->moderation_author, 32))) rc = SQLITE_AUTH;
    if (!rc && text && !chat_utf8_valid(text)) rc = SQLITE_MISMATCH;
    if (!rc) rc = moderation_target(db, request, group, text, &unchanged);
    if (!rc && !unchanged && root && topo_node_sqlite_channel_get_priv(db, channel, seed)) rc = SQLITE_AUTH;
    if (!rc && !unchanged) rc = admin_state_moderation_write(db, group, root ? group : actor, root ? seed : actor_seed,
        timestamp, request->moderation_author, request->message_id, text, journal_changed);
    if (!rc && *journal_changed) rc = -chat_log_apply_admin(db, channel, history_changed);
    OPENSSL_cleanse(seed, sizeof(seed));
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT moderation refused ch=%s id=%s action=%s rc=%d (%s)",
        channel, sc_public_key_hex(request->message_id, (char[65]){0}), text ? "edit" : "delete", rc, sqlite3_errstr(rc));
    else DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "CHAT moderation staged ch=%s id=%s action=%s root=%d journal=%d history=%d",
        channel, sc_public_key_hex(request->message_id, (char[65]){0}), text ? "edit" : "delete", root, *journal_changed, *history_changed);
    return rc;
}

static int editor_snapshot(sqlite3* db, const char* channel, const uint8_t member[32], struct chat_admin_member_view* view,
    uint8_t group[32], uint8_t self[32], int* root) {
    memset(view, 0, sizeof(*view));
    int joining;
    int rc = editor_identity(db, channel, group, self, root, &joining);
    unsigned policy;
    if (!rc) rc = admin_state_policy(db, group, &policy);
    struct admin_member_state author, target;
    if (!rc) rc = admin_state_member(db, group, self, &author);
    if (!rc) rc = admin_state_member(db, group, member, &target);
    if (rc) return rc;
    view->active = target.active && !target.banned;
    view->rights = admin_state_member_rights(&target);
    view->flags = (target.verified ? CHAT_ADMIN_VERIFIED : 0) | (target.supernode ? CHAT_ADMIN_SUPERNODE : 0) |
        (target.storage ? CHAT_ADMIN_STORAGE : 0);
    memcpy(view->join, target.join, sizeof(view->join));
    if (joining || !author.active || author.banned || !view->active) return SQLITE_OK;
    unsigned rights = *root ? ADMIN_RIGHT_ALL : admin_state_member_rights(&author);
    if (rights & ADMIN_RIGHT_ADD_ADMIN) view->grant = *root ? rights : rights & ~target.denied;
    if (rights & ADMIN_RIGHT_REMOVE_ADMIN) view->revoke = *root ? rights : rights & ~target.owner_rights;
    if (rights & ADMIN_RIGHT_VERIFY) view->editable_flags |= CHAT_ADMIN_VERIFIED;
    if (rights & ADMIN_RIGHT_INFRASTRUCTURE) view->editable_flags |= CHAT_ADMIN_SUPERNODE | CHAT_ADMIN_STORAGE;
    view->can_exclude = (rights & ADMIN_RIGHT_EXCLUDE) && memcmp(self, member, 32);
    return SQLITE_OK;
}

int chat_admin_member_read(sqlite3* db, const char* channel, const uint8_t member[32], struct chat_admin_member_view* view) {
    uint8_t group[32], self[32];
    int root;
    int rc = !db || !chat_channel_valid(channel) || !member || !view ? SQLITE_MISUSE : editor_snapshot(db, channel, member, view, group, self, &root);
    if (rc && rc != SQLITE_NOTFOUND) DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "CHAT member editor read channel=%s rc=%d", channel ? channel : "", rc);
    return rc;
}

static int editor_mask(const char* json, const char* key, unsigned limit, unsigned* mask) {
    char value[16], *end;
    if (json_flat_get(json, key, value, sizeof(value)) || value[0] < '0' || value[0] > '9') return SQLITE_MISMATCH;
    unsigned long parsed = strtoul(value, &end, 10);
    if (*end || parsed > limit || strlen(value) >= 4) return SQLITE_MISMATCH;
    *mask = (unsigned)parsed;
    return SQLITE_OK;
}

static int editor_apply(sqlite3* db, struct member_sync_write_context* context, const char* channel, const uint8_t member[32],
    const char* nickname, const char* json, const char* action, struct group_policy_update** admission) {
    char join_hex[130];
    uint8_t join[64], group[32], self[32], seed[32] = {0};
    int exclude = !strcmp(action, "exclude"), root = 0, changed = 0;
    if ((!exclude && strcmp(action, "edit")) || json_flat_get(json, "join", join_hex, sizeof(join_hex)) || strlen(join_hex) != 128 ||
        sc_hex_to_binary(join_hex, join, sizeof(join))) return SQLITE_MISMATCH;
    struct chat_admin_member_view view;
    int rc = editor_snapshot(db, channel, member, &view, group, self, &root);
    if (rc) return rc;
    if (memcmp(self, context->public_key, sizeof(self))) return SQLITE_AUTH;
    if (!view.active || memcmp(view.join, join, sizeof(join))) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT member editor outdated JOIN channel=%s member=%s active=%d expected=%.16s current=%.16s",
            channel, sc_public_key_hex(member, (char[65]){0}), view.active, join_hex, sc_public_key_hex(view.join, (char[65]){0}));
        return SQLITE_BUSY;
    }
    unsigned grant = 0, revoke = 0, flags = view.flags;
    if (exclude) {
        if (!view.can_exclude) return SQLITE_AUTH;
    } else {
        unsigned old_rights, old_flags, rights;
        rc = editor_mask(json, "rights_from", ADMIN_RIGHT_ALL, &old_rights);
        if (!rc) rc = editor_mask(json, "rights_to", ADMIN_RIGHT_ALL, &rights);
        if (!rc) rc = editor_mask(json, "flags_from", 7, &old_flags);
        if (!rc) rc = editor_mask(json, "flags_to", 7, &flags);
        if (rc) return rc;
        if (view.rights != old_rights || view.flags != old_flags) {
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT member editor outdated values channel=%s member=%s rights=%u/%u flags=%u/%u",
                channel, sc_public_key_hex(member, (char[65]){0}), old_rights, view.rights, old_flags, view.flags);
            return SQLITE_BUSY;
        }
        grant = rights & ~old_rights;
        revoke = old_rights & ~rights;
        if ((grant & ~view.grant) || (revoke & ~view.revoke) || ((flags ^ old_flags) & ~view.editable_flags)) return SQLITE_AUTH;
    }
    if (exclude || grant || revoke || flags != view.flags) {
        if (root && topo_node_sqlite_channel_get_priv(db, channel, seed)) {
            OPENSSL_cleanse(seed, sizeof(seed));
            return SQLITE_AUTH;
        }
        const uint8_t* signer = root ? group : self;
        const uint8_t* key = root ? seed : context->private_key;
        if (exclude) {
            struct member_log_head cutoff;
            rc = -member_log_valid_head(db, channel, member, &cutoff, NULL);
            if (!rc) rc = admin_state_exclude_write(db, group, signer, key, member, context->now, join, &cutoff, &changed);
            DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "CHAT exclude staged channel=%s member=%s cutoff=%llu changed=%d rc=%d",
                channel, sc_public_key_hex(member, (char[65]){0}), rc ? 0 : (unsigned long long)cutoff.seq, changed, rc);
        } else {
            if (flags != view.flags) {
                rc = admin_state_chat_member_flags_write(db, group, signer, key, member, context->now,
                    !!(flags & CHAT_ADMIN_VERIFIED), !!(flags & CHAT_ADMIN_SUPERNODE), !!(flags & CHAT_ADMIN_STORAGE), &changed);
            }
            if (!rc && (grant || revoke)) {
                int rights_changed = 0;
                rc = admin_state_rights_write(db, group, signer, key, member, context->now, grant, revoke, &rights_changed);
                changed |= rights_changed;
            }
            DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "CHAT member edit staged channel=%s member=%s grant=%u revoke=%u flags=%u changed=%d rc=%d",
                channel, sc_public_key_hex(member, (char[65]){0}), grant, revoke, flags, changed, rc);
        }
        OPENSSL_cleanse(seed, sizeof(seed));
    }
    if (!rc && !exclude && nickname) rc = chat_member_write_nickname(db, channel, member, nickname);
    if (!rc && changed) {
        if (exclude || flags != view.flags) rc = -chat_log_apply_admin(db, channel, &context->chat_history_changed);
        if (!rc && group_policy_project(db, context->self, channel, admission)) rc = SQLITE_ERROR;
        if (!rc) context->journal_changed = 1;
    }
    return rc;
}

int chat_admin_member_write(sqlite3* db, struct member_sync_write_context* context, const char* channel,
    const uint8_t member[32], const char* nickname, const char* json, const char* action, struct group_policy_update** admission) {
    int rc = editor_apply(db, context, channel, member, nickname, json, action, admission);
    if (rc) DEBUG_WARN(DEBUG_CATEGORY_GROUP, "CHAT member action refused channel=%s member=%s action=%s rc=%d (%s)",
        channel, sc_public_key_hex(member, (char[65]){0}), action, rc, sqlite3_errstr(rc));
    return rc;
}

/* Восстановить единую идентичность из seed и сверить её с ключом существующей группы. */
static int admin_identity_matches(const uint8_t seed[32], const uint8_t x_private[32], const uint8_t x[32], const uint8_t ed[32]) {
    uint8_t derived_x[32], derived_secret[32], derived_ed[32];
    int rc = sc_identity_from_seed(seed, derived_x, derived_secret, derived_ed);
    int matches = rc == SC_OK && !memcmp(derived_ed, ed, 32) && !memcmp(derived_x, x, 32) &&
        !CRYPTO_memcmp(derived_secret, x_private, 32);
    OPENSSL_cleanse(derived_secret, sizeof(derived_secret));
    return matches;
}

struct admin_job {
    struct member_sync_write_context context; /* Собственная identity/seed, SQL не обращается к instance. */
    char channel[65];
    uint64_t group;
    uint8_t peer[32]; /* Ed25519 адресата или проверенного отправителя. */
    uint8_t ed_private[32], x_private[32]; /* Вход import либо выход READ, очистить после done. */
    struct group_policy_update* admission;
    int importing, changes;
    struct UTUN_INSTANCE* inst; /* Только uasync guard/done/cleanup. */
    uint64_t core_generation, group_generation, registration;
};

static int admin_current(const struct admin_job* job) {
    struct UTUN_INSTANCE* inst = job->inst;
    struct TOPO_GROUP* group = inst->topo_groups ? topo_groups_find(inst->topo_groups, job->group) : NULL;
    return !inst->destroying && inst->group_started && chat_core_generation(inst) == job->core_generation &&
        inst->router_bindings.callbacks[ETCP_RT_ID_ADMIN_KEY] == admin_key_recv_cb &&
        inst->chat_admin_generation == job->registration && group && !group->stopping && group->generation == job->group_generation &&
        topo_group_chat_key_allowed(inst, job->group, job->peer);
}
static int admin_guard(void* data) {
    struct admin_job* job = data;
    if (!admin_current(job)) return 0;
    job->context.now = ntp_time_get_us(job->inst);
    return 1;
}

static int admin_channel_read(sqlite3* db, struct admin_job* job, uint8_t x[32], uint8_t ed[32]) {
    sqlite3_stmt* st = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT x25519_pubkey,ed25519_pubkey,x25519_privkey,ed25519_privkey"
        " FROM channels WHERE channel_id=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_text(st, 1, job->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        uint8_t* outputs[] = {x, ed, job->x_private, job->ed_private};
        rc = SQLITE_OK;
        for (unsigned i = 0; i < (job->importing ? 2u : 4u); i++) {
            const void* value = sqlite3_column_blob(st, (int)i);
            if (sqlite3_column_type(st, (int)i) != SQLITE_BLOB || sqlite3_column_bytes(st, (int)i) != 32 || !value) {
                rc = sqlite3_errcode(db) == SQLITE_NOMEM ? SQLITE_NOMEM : i >= 2 ? SQLITE_AUTH : SQLITE_CORRUPT; break;
            }
            memcpy(outputs[i], value, 32);
        }
    } else if (rc == SQLITE_DONE) rc = SQLITE_NOTFOUND;
    int final = sqlite3_finalize(st); if (!rc) rc = final;
    return rc;
}

static int admin_work(sqlite3* db, void* data) {
    struct admin_job* job = data; uint8_t x[32], ed[32]; int rc = SQLITE_OK;
    const uint8_t* participants[] = {job->context.public_key, job->peer};
    for (unsigned i = 0; i < 2; i++) {
        enum ms_author_status status = member_sync_verify_author(db, job->channel, participants[i], &rc);
        if (status != MS_AUTHOR_ACTIVE) return status == MS_AUTHOR_ERROR ? rc : SQLITE_AUTH;
    }
    rc = admin_channel_read(db, job, x, ed); if (rc) return rc;
    if (!admin_identity_matches(job->ed_private, job->x_private, x, ed)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: channel key mismatch ch=%s importing=%d", CA_ID, job->channel, job->importing);
        return SQLITE_AUTH;
    }
    if (!job->importing) return SQLITE_OK;
    sqlite3_stmt* st = NULL;
    rc = sqlite3_prepare_v2(db, "UPDATE channels SET x25519_privkey=?, ed25519_privkey=? WHERE channel_id=?", -1, &st, NULL);
    if (!rc) rc = sqlite3_bind_blob(st, 1, job->x_private, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_blob(st, 2, job->ed_private, 32, SQLITE_STATIC);
    if (!rc) rc = sqlite3_bind_text(st, 3, job->channel, -1, SQLITE_STATIC);
    if (!rc) rc = sqlite3_step(st);
    if (rc == SQLITE_DONE) rc = sqlite3_changes(db) == 1 ? SQLITE_OK : SQLITE_CONSTRAINT;
    int final = sqlite3_finalize(st); if (!rc) rc = final;
    if (!rc) rc = chat_core_save_member_write(db, &job->context, job->channel, job->context.public_key, NULL,
        "{\"admin\":\"yes\"}", &job->admission, &job->changes);
    return rc;
}

static void admin_done(void* data, const struct db_async_result* result) {
    struct admin_job* job = data;
    if (result->status) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: database failed ch=%s peer=%s import=%d status=%d rc=%d: %s",
            CA_ID, job->channel, sc_public_key_hex(job->peer, (char[65]){0}), job->importing, result->status, result->sqlite_code, result->message); return;
    }
    if (!admin_current(job)) { DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "%s: completed after owner stop ch=%s", CA_ID, job->channel); return; }
    if (job->importing) {
        if (job->admission) { struct group_policy_update* update = job->admission; job->admission = NULL; group_policy_publish(job->inst, update); }
        if (admin_current(job) && job->changes)
            member_sync_record_committed(job->inst, job->channel, job->context.public_key, (unsigned)job->changes);
        if (admin_current(job) && job->context.journal_changed) chat_admin_sync_changed(job->inst, job->group);
        if (!admin_current(job)) return;
        uint8_t event[1 + sizeof(job->channel) + 32]; size_t length = strlen(job->channel); event[0] = (uint8_t)length;
        memcpy(event + 1, job->channel, length); memcpy(event + 1 + length, job->peer, 32);
        chat_event_post(job->inst, CHAT_EVT_ADMIN_KEY_RECEIVED, event, (int)length + 33);
        DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "%s: keys and admin role committed ch=%s from=%s", CA_ID,
            job->channel, sc_public_key_hex(job->peer, (char[65]){0}));
    } else {
        struct ll_entry* entry = ll_alloc_lldgram(1 + CHAT_ADMIN_KEY_PAYLOAD_SIZE);
        if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: send packet allocation failed ch=%s", CA_ID, job->channel); return; }
        entry->dgram[0] = ETCP_RT_ID_ADMIN_KEY;
        memcpy(entry->dgram + 1, job->ed_private, 32); memcpy(entry->dgram + 33, job->x_private, 32);
        entry->len = 1 + CHAT_ADMIN_KEY_PAYLOAD_SIZE;
        int rc = etcp_route_send_key(job->inst, job->group, job->peer, entry, 1, ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT);
        if (rc) DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: encrypted key send failed ch=%s peer=%s rc=%d",
            CA_ID, job->channel, sc_public_key_hex(job->peer, (char[65]){0}), rc);
        else DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "%s: encrypted keys sent ch=%s peer=%s", CA_ID,
            job->channel, sc_public_key_hex(job->peer, (char[65]){0}));
    }
}
static void admin_free(void* data) {
    struct admin_job* job = data; group_policy_discard(job->admission);
    OPENSSL_cleanse(job->context.private_key, 32); OPENSSL_cleanse(job->ed_private, 32); OPENSSL_cleanse(job->x_private, 32); u_free(job);
}
static void admin_submit(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t peer[32], const uint8_t* ed, const uint8_t* x) {
    struct TOPO_GROUP* group = inst->topo_groups ? topo_groups_find(inst->topo_groups, group_id) : NULL;
    if (!chat_core_generation(inst) || !group || group->stopping || !inst->chat_admin_generation ||
        inst->router_bindings.callbacks[ETCP_RT_ID_ADMIN_KEY] != admin_key_recv_cb ||
        !topo_group_chat_key_allowed(inst, group_id, peer)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "%s: inactive or unauthorized request group=%llu peer=%s", CA_ID,
            (unsigned long long)group_id, sc_public_key_hex(peer, (char[65]){0})); return;
    }
    struct admin_job* job = u_calloc(1, sizeof(*job));
    if (!job) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: cannot reserve key request group=%llu", CA_ID, (unsigned long long)group_id); return; }
    job->inst = inst; job->group = group_id; memcpy(job->peer, peer, 32); job->importing = ed != NULL;
    job->registration = inst->chat_admin_generation; job->core_generation = chat_core_generation(inst); job->group_generation = group->generation;
    strcpy(job->channel, group->channel_id);
    if (ed) { memcpy(job->ed_private, ed, 32); memcpy(job->x_private, x, 32); }
    job->context.self = inst->node_id;
    memcpy(job->context.public_key, inst->my_ed25519_pubkey, 32); memcpy(job->context.private_key, inst->my_ed25519_privkey, 32);
    db_async_run(inst->db_worker, &(struct db_async_task){.name=ed ? "admin-key-import" : "admin-key-export",
        .mode=ed ? DB_ASYNC_WRITE : DB_ASYNC_READ, .data=job, .guard=admin_guard, .work=admin_work, .done=admin_done, .cleanup=admin_free});
}

/* ─── приём переданного ключа ───
 * payload: [ed25519_priv:32][x25519_priv:32]. Группу аутентифицирует Router.
 */
static void admin_key_recv_cb(struct ETCP_CONN* conn, struct ll_entry* entry) {
    if (!entry) return;
    if (conn && entry->dgram && entry->len == ROUTER_SVC_PAYLOAD_OFF) {
        queue_dgram_free(entry); queue_entry_free(entry); return; // У сервиса нет собственного состояния соединения.
    }
    if (!conn || !entry->dgram || entry->len != ROUTER_SVC_PAYLOAD_OFF + CHAT_ADMIN_KEY_PAYLOAD_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "%s: recv — invalid delivery len=%u", CA_ID, entry->len);
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }
    struct UTUN_INSTANCE* inst = conn->instance;
    if (!inst) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: recv — no instance", CA_ID);
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }
    struct chat_core_ctx* cc = CC(inst);
    if (!cc || !cc->initialized || (!cc->db && !db_async_can_write(inst->db_worker))) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: recv — not initialized", CA_ID);
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }
    if (!db_async_can_write(inst->db_worker) && !sqlite3_get_autocommit(cc->db)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: recv — import rejected inside external transaction", CA_ID);
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }

    const uint8_t* d = entry->dgram;
    const uint8_t* from_ed = d + ROUTER_SVC_SRC_ED_OFF;

    const uint8_t* payload = d + ROUTER_SVC_PAYLOAD_OFF;
    uint64_t group_id; memcpy(&group_id, d + ROUTER_SVC_GROUP_OFF, 8);
    const uint8_t* ed_priv = payload;
    const uint8_t* x_priv = payload + 32;
    if (!topo_group_chat_key_allowed(inst, group_id, from_ed)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "%s: key import denied group=%llu sender=%s", CA_ID,
            (unsigned long long)group_id, sc_public_key_hex(from_ed, (char[65]){0}));
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }
    if (db_async_can_write(inst->db_worker)) {
        admin_submit(inst, group_id, from_ed, ed_priv, x_priv);
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }

    char ch_id[65]; strcpy(ch_id, topo_groups_channel(inst->topo_groups, group_id));

    /* проверить, что ключи соответствуют публичным ключам канала (защита от подлога) */
    uint8_t ch_x_pub[32], ch_ed_pub[32];
    if (topo_node_sqlite_channel_get(cc->db, ch_id, NULL, 0, NULL, ch_x_pub, ch_ed_pub, NULL) != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: recv — no channel ch=%s from %s, drop",
                    CA_ID, ch_id, sc_public_key_hex(from_ed, (char[65]){0}));
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }

    if (!admin_identity_matches(ed_priv, x_priv, ch_x_pub, ch_ed_pub)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: recv — key mismatch for ch=%s from %s, drop",
                    CA_ID, ch_id, sc_public_key_hex(from_ed, (char[65]){0}));
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }

    if (topo_node_sqlite_channel_set_privs(cc->db, ch_id, x_priv, ed_priv) != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: recv — set_privs FAILED ch=%s from %s",
                    CA_ID, ch_id, sc_public_key_hex(from_ed, (char[65]){0}));
        if (!sqlite3_get_autocommit(cc->db)) {
            DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: recv — rollback left transaction open ch=%s; restart required", CA_ID, ch_id);
            inst->running = 0;
        }
        queue_dgram_free(entry); queue_entry_free(entry); return;
    }

    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "%s: received admin key ch=%s from %s — imported, now co-owner",
               CA_ID, ch_id, sc_public_key_hex(from_ed, (char[65]){0}));

    /* Другие узлы проверяют право приглашать по подписанной роли, а не по наличию нашего приватного ключа. */
    struct chat_member_tags* tags = chat_member_tags_load(inst, ch_id, inst->my_ed25519_pubkey);
    if (!tags || chat_member_tags_set(tags, "admin", "yes") || chat_member_tags_commit(inst, tags))
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: co-owner key imported, publishing admin role failed ch=%s", CA_ID, ch_id);
    chat_member_tags_free(tags);

    uint8_t evt[97];
    uint8_t cl = (uint8_t)strlen(ch_id);
    evt[0] = cl; memcpy(evt + 1, ch_id, cl);
    memcpy(evt + 1 + cl, from_ed, 32);
    chat_event_post(inst, CHAT_EVT_ADMIN_KEY_RECEIVED, evt, 1 + cl + 32);

    queue_dgram_free(entry); queue_entry_free(entry);
}

/* ─── жизненный цикл ─── */

int chat_admin_init(struct UTUN_INSTANCE* inst) {
    if (!inst || inst->chat_admin_generation == UINT64_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: invalid instance/exhausted registration", CA_ID); return -1;
    }
    if (etcp_router_bind(inst, ETCP_RT_ID_ADMIN_KEY, admin_key_recv_cb) != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: etcp_router_bind failed", CA_ID);
        return -1;
    }
    if (etcp_router_require_crypto(inst, ETCP_RT_ID_ADMIN_KEY, ROUTER_FLAG_SIGNED | ROUTER_FLAG_ENCRYPTED) ||
        etcp_router_set_authorize(inst, ETCP_RT_ID_ADMIN_KEY, topo_group_chat_key_allowed)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: router access policy initialization failed", CA_ID);
        etcp_router_unbind(inst, ETCP_RT_ID_ADMIN_KEY); return -1;
    }
    inst->chat_admin_generation++;
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "%s: initialized generation=%llu", CA_ID, (unsigned long long)inst->chat_admin_generation);
    return 0;
}

void chat_admin_destroy(struct UTUN_INSTANCE* inst) {
    if (!inst) return;
    if (inst->chat_admin_generation < UINT64_MAX) inst->chat_admin_generation++;
    etcp_router_unbind(inst, ETCP_RT_ID_ADMIN_KEY);
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "%s: destroyed", CA_ID);
}

/* ─── передача прав (вызывается из uasync-потока) ─── */

void chat_core_transfer_admin(struct UTUN_INSTANCE* inst, const char* ch_id, const uint8_t target_ed[32]) {
    if (inst && db_async_can_write(inst->db_worker)) {
        uint64_t group = topo_groups_channel_slot(inst->topo_groups, ch_id);
        if (!group || !target_ed) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: invalid transfer target/channel", CA_ID); return; }
        admin_submit(inst, group, target_ed, NULL, NULL); return;
    }
    struct chat_core_ctx* cc = inst ? CC(inst) : NULL;
    if (!cc || !cc->initialized || !cc->db) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: transfer — not initialized", CA_ID);
        return;
    }
    if (!ch_id || !ch_id[0] || target_ed == 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: transfer — invalid args ch=%s target=%s",
                    CA_ID, ch_id ? ch_id : "(null)", sc_public_key_hex(target_ed, (char[65]){0}));
        return;
    }

    uint64_t group_id = topo_groups_channel_slot(inst->topo_groups, ch_id);
    if (!group_id || !topo_group_chat_key_allowed(inst, group_id, target_ed)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "%s: transfer denied ch=%s target=%s", CA_ID,
                   ch_id, sc_public_key_hex(target_ed, (char[65]){0})); return;
    }
    uint8_t x_priv[32], ed_priv[32];
    if (topo_node_sqlite_channel_get_privs(cc->db, ch_id, x_priv, ed_priv) != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: transfer — no channel privkey ch=%s (not owner?)", CA_ID, ch_id);
        return;
    }

    uint8_t payload[CHAT_ADMIN_KEY_PAYLOAD_SIZE];
    memcpy(payload, ed_priv, 32);
    memcpy(payload + 32, x_priv, 32);

    struct ll_entry* entry = queue_entry_new(0);
    if (!entry) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: transfer — queue_entry_new failed", CA_ID); return; }
    entry->dgram = u_malloc(1 + sizeof(payload));
    if (!entry->dgram) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: transfer — payload allocation failed", CA_ID); queue_entry_free(entry); return; }
    entry->dgram[0] = ETCP_RT_ID_ADMIN_KEY;
    memcpy(entry->dgram + 1, payload, sizeof(payload));
    entry->len = 1 + (uint16_t)sizeof(payload);

    int rc = etcp_route_send_key(inst, group_id, target_ed, entry, 1,
                             ROUTE_CRYPTO_SIGN | ROUTE_CRYPTO_ENCRYPT);
    if (rc != 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "%s: transfer — etcp_route_send FAILED rc=%d ch=%s → %s",
                    CA_ID, rc, ch_id, sc_public_key_hex(target_ed, (char[65]){0}));
        return;
    }
    DEBUG_INFO(DEBUG_CATEGORY_CHAT_SYNC, "%s: admin key sent ch=%s → %s (encrypted+signed)",
               CA_ID, ch_id, sc_public_key_hex(target_ed, (char[65]){0}));
}

void chat_core_transfer_admin_trampoline(void* arg) {
    struct chat_transfer_admin_req* req = (struct chat_transfer_admin_req*)arg;
    if (!req) return;
    chat_core_transfer_admin(req->inst, req->ch_id, req->target_ed);
    u_free(req);
}
