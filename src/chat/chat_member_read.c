#include "chat_member_read.h"
#include "chat_core.h"
#include "../config_parser.h"
#include "../../lib/platform_compat.h"
#include "../group/admin_state.h"
#include "../routing_layer/devgroup.h"
#include "../routing_layer/topo_node.h"
#include "../transport_layer/secure_channel.h"
#include "../member_files/protocol.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

int chat_member_exists_read(sqlite3* db, const char* channel, const uint8_t ed[32], int* found) {
    if (!db || !chat_channel_valid(channel) || !ed || mf_zero(ed, 32) || !found) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member existence READ: invalid database/channel/node/output"); return SQLITE_MISUSE;
    }
    char sql[160]; snprintf(sql, sizeof(sql), "SELECT 1 FROM \"peers_%s\" WHERE ed25519_pubkey=? AND record_state=0", channel);
    sqlite3_stmt* st = NULL; const char* stage = "prepare"; int exists = 0;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (rc == SQLITE_OK) { stage = "bind Ed25519"; rc = sqlite3_bind_blob(st, 1, ed, 32, SQLITE_STATIC); }
    if (rc == SQLITE_OK) { stage = "step"; rc = sqlite3_step(st); }
    if (rc == SQLITE_ROW || rc == SQLITE_DONE) { exists = rc == SQLITE_ROW; rc = SQLITE_OK; }
    int final = sqlite3_finalize(st); if (rc == SQLITE_OK) { rc = final; stage = "finalize"; }
    if (rc != SQLITE_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member existence READ failed ch=%s peer=%s stage=%s rc=%d (%s): %s",
            channel, sc_public_key_hex(ed, (char[65]){0}), stage, rc, sqlite3_errstr(rc), sqlite3_errmsg(db)); return rc;
    }
    *found = exists; return SQLITE_OK;
}

/* SQLite JSON/text остаётся заимствованным только до заполнения одной собственной строки. */
static int read_text(sqlite3_stmt* statement, int column, const char** out) {
    *out = "";
    int type = sqlite3_column_type(statement, column);
    if (type == SQLITE_NULL) return SQLITE_OK;
    if (type != SQLITE_TEXT) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ text type column=%d type=%d expected=%d", column, type, SQLITE_TEXT);
        return SQLITE_CORRUPT;
    }
    const char* value = (const char*)sqlite3_column_text(statement, column);
    int bytes = sqlite3_column_bytes(statement, column);
    if (!value) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ text allocation column=%d", column); return SQLITE_NOMEM; }
    if (bytes < 0 || memchr(value, 0, (size_t)bytes)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ text contains invalid length/NUL column=%d bytes=%d", column, bytes);
        return SQLITE_CORRUPT;
    }
    *out = value; return SQLITE_OK;
}

/* Роль задана накопительной строкой: учитывается последний e/d, как при проверке owner-блока. */
static int enabled(const char* value) {
    int result = 0;
    for (const char* p = value; *p; p++) if (*p == 'e' || *p == 'd') result = *p == 'e';
    return result;
}

/* Ссылка на файловый аватар проверяется до копирования; неверная ссылка не даёт аватар. */
static void read_avatar(struct chat_member_display* member, const char* server, const char* file) {
    if (!server[0] && !file[0]) return;
    uint8_t ed[32];
    if (strspn(server, "0123456789abcdef") != 64 || server[64] || sc_hex_to_binary(server, ed, sizeof(ed)) ||
        mf_zero(ed, sizeof(ed)) || !mf_avatar_manifest_valid(file)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT, "avatar: invalid profile reference node=%s server=%.64s",
                   sc_public_key_hex(member->ed25519, (char[65]){0}), server);
        return;
    }
    memcpy(member->avatar_server, ed, sizeof(ed));
    memcpy(member->avatar_file, file, sizeof(member->avatar_file));
}

/* Запись уже проверена при сохранении; сверяем ключ участника перед чтением типа. */
static uint8_t read_client_type(sqlite3_stmt* statement, int column, const uint8_t ed[32]) {
    if (sqlite3_column_type(statement, column) == SQLITE_NULL) return UINT8_MAX;
    const void* record = sqlite3_column_blob(statement, column);
    int size = sqlite3_column_bytes(statement, column);
    struct TOPOMSG_NODE header;
    if (!record || size < (int)sizeof(header)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "member device: short or unavailable snapshot peer=%s bytes=%d",
            sc_public_key_hex(ed, (char[65]){0}), size);
        return UINT8_MAX;
    }
    memcpy(&header, record, sizeof(header));
    if (memcmp(header.ed25519_public_key, ed, 32) || header.client_type > CLIENT_TYPE_MOBILE) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "member device: invalid snapshot identity or type peer=%s snapshot_peer=%s type=%u",
            sc_public_key_hex(ed, (char[65]){0}), sc_public_key_hex(header.ed25519_public_key, (char[65]){0}), header.client_type);
        return UINT8_MAX;
    }
    return header.client_type;
}

/* Публичный адрес за NAT не означает прямой IP. Критерии IP совпадают с nat_detection. */
static int member_address_type(sqlite3_stmt* address) {
    int type = sqlite3_column_int(address, 0), inbound = sqlite3_column_int(address, 1);
    if (type == ADDR_TYPE_NAT_EIM) {
        if (inbound == ADDRESS_IN_OPEN) return CHAT_NAT_EIM_OPEN;
        return inbound == ADDRESS_IN_CONTACT ? CHAT_NAT_EIM_PUNCH : CHAT_NAT_EIM_UNTESTED;
    }
    if (type != ADDR_TYPE_NETIF && type != ADDR_TYPE_NAT) return type;
    int config = sqlite3_column_int(address, 3);
    if (inbound != ADDRESS_IN_UNKNOWN || sqlite3_column_int(address, 2) == TOPO_ADDR_NAT ||
        (config != CFG_SERVER_TYPE_UNKNOWN && config != CFG_SERVER_TYPE_PUBLIC)) return type;
    if (sqlite3_column_int(address, 6) == ADDRESS_MAP_REAL_IP) return CHAT_NAT_DIRECT_UNTESTED;
    int family = sqlite3_column_int(address, 4);
    const uint8_t* ip = sqlite3_column_blob(address, 5);
    int size = sqlite3_column_bytes(address, 5);
    const uint8_t* observed = sqlite3_column_blob(address, 7);
    if (ip && observed && size && sqlite3_column_bytes(address, 7) == size && memcmp(ip, observed, size))
        return CHAT_NAT_UNKNOWN;
    if (ip && family == 4 && size == 4) {
        uint32_t v4;
        memcpy(&v4, ip, sizeof(v4));
        if (ip_is_public(v4)) return CHAT_NAT_DIRECT_UNTESTED;
    } else if (ip && family == 6 && size == 16 && (ip[0] & 0xe0) == 0x20) return CHAT_NAT_DIRECT_UNTESTED;
    return type;
}

/* Один подготовленный запрос на весь список. Сначала измеренные варианты, затем предположения. */
static int read_member_nat(sqlite3_stmt* addresses, sqlite3_stmt* member, uint8_t* result) {
    static const uint8_t priority[] = {
        CHAT_NAT_DIRECT, CHAT_NAT_EIM_OPEN, CHAT_NAT_EIM_PUNCH, CHAT_NAT_DIRECT_FILTERED, CHAT_NAT_STRICT,
        CHAT_NAT_EIM_UNTESTED, CHAT_NAT_DIRECT_UNTESTED, CHAT_NAT_UNKNOWN, CHAT_NAT_INTERFACE
    };
    *result = CHAT_NAT_NO_ADDRESS;
    if (sqlite3_column_type(member, 9) == SQLITE_NULL) return SQLITE_OK;
    int rc = sqlite3_bind_value(addresses, 1, sqlite3_column_value(member, 9));
    size_t best = sizeof(priority);
    if (rc == SQLITE_OK) while ((rc = sqlite3_step(addresses)) == SQLITE_ROW) {
        int type = member_address_type(addresses);
        for (size_t i = 0; i < best; i++) if (priority[i] == type) {
            best = i;
            *result = priority[i];
            break;
        }
    }
    int reset = sqlite3_reset(addresses);
    if (rc == SQLITE_DONE) rc = reset;
    if (rc != SQLITE_OK) DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ addresses failed rc=%d (%s)", rc, sqlite3_errstr(rc));
    return rc;
}

/* Только собственные значения: даже последующие изменения БД не меняют полученную строку. */
static int read_member(sqlite3* db, sqlite3_stmt* statement, sqlite3_stmt* addresses, const uint8_t* self, struct chat_member_display* member) {
    memset(member, 0, sizeof(*member)); member->rtt = UINT16_MAX;
    if (sqlite3_column_type(statement, 0) != SQLITE_BLOB || sqlite3_column_bytes(statement, 0) != sizeof(member->ed25519)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ invalid Ed25519 type=%d bytes=%d",
            sqlite3_column_type(statement, 0), sqlite3_column_bytes(statement, 0)); return SQLITE_CORRUPT;
    }
    const void* ed = sqlite3_column_blob(statement, 0);
    if (!ed) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ Ed25519 unavailable"); return SQLITE_NOMEM; }
    memcpy(member->ed25519, ed, sizeof(member->ed25519));
    const char *name, *nickname, *tags[7];
    int rc = read_text(statement, 1, &name);
    if (rc == SQLITE_OK) rc = read_text(statement, 2, &nickname);
    for (int i = 0; rc == SQLITE_OK && i < 7; i++) rc = read_text(statement, 10 + i, &tags[i]);
    if (rc != SQLITE_OK) return rc;
    member->storage = (uint8_t)sqlite3_column_int(statement, 3);
    int deleted = sqlite3_column_int(statement, 4) != 0;
    member->storage_role = !deleted && sqlite3_column_int(statement, 5) == 0 && sqlite3_column_int(statement, 6) == 64 &&
        !strcmp(tags[4], "yes");
    member->is_self = self && !sqlite3_column_int(statement, 5) && !memcmp(member->ed25519, self, 32);
    if (!strcmp(tags[0], "yes")) member->flags |= CHAT_MEMBER_FLAG_SUPERNODE;
    if (enabled(tags[1])) member->flags |= CHAT_MEMBER_FLAG_ADMIN;
    if (enabled(tags[2])) member->flags |= CHAT_MEMBER_FLAG_MODER;
    if (deleted) member->flags |= CHAT_MEMBER_FLAG_DELETED;
    if (sqlite3_column_int(statement, 7)) member->flags |= CHAT_MEMBER_FLAG_RADIO_MUTED;
    member->verified = !strcmp(tags[3], "yes");
    if (sqlite3_column_bytes(statement, 18) == 32 && !sqlite3_column_int(statement, 5)) {
        struct admin_member_state state;
        rc = admin_state_member(db, sqlite3_column_blob(statement, 18), member->ed25519, &state);
        if (rc) return rc;
        unsigned rights = admin_state_member_rights(&state);
        member->flags &= ~(CHAT_MEMBER_FLAG_SUPERNODE | CHAT_MEMBER_FLAG_ADMIN | CHAT_MEMBER_FLAG_MODER | CHAT_MEMBER_FLAG_DELETED);
        if (state.active && state.supernode) member->flags |= CHAT_MEMBER_FLAG_SUPERNODE;
        if (rights) member->flags |= CHAT_MEMBER_FLAG_ADMIN;
        if (rights & (ADMIN_RIGHT_EDIT_MESSAGE | ADMIN_RIGHT_DELETE_MESSAGE)) member->flags |= CHAT_MEMBER_FLAG_MODER;
        if (!state.active && (state.banned || !mf_zero(state.join, sizeof(state.join)))) member->flags |= CHAT_MEMBER_FLAG_DELETED;
        member->verified = state.active && state.verified;
        member->storage_role = state.active && state.storage;
    }
    member->node_type = (uint8_t)sqlite3_column_int(statement, 8);
    rc = read_member_nat(addresses, statement, &member->nat_type);
    if (rc != SQLITE_OK) return rc;
    DEBUG_TRACE(DEBUG_CATEGORY_CHAT_SYNC, "member READ ed=%.16s inbound profile=%u",
        sc_public_key_hex(member->ed25519, (char[65]){0}), (unsigned)member->nat_type);
    member->client_type = read_client_type(statement, 17, member->ed25519);
    read_avatar(member, tags[5], tags[6]);
    const char* label = nickname[0] ? nickname : name;
    if (label[0]) snprintf(member->name, sizeof(member->name), "%s", label);
    else snprintf(member->name, sizeof(member->name), "%.16s", sc_public_key_hex(member->ed25519, (char[65]){0}));
    int group = devgroup_member(db, member->ed25519, member->devgroup, member->devgroup_name);
    if (group < 0) {
        int rc = -group;
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ device group failed ed=%s rc=%d: %s",
            sc_public_key_hex(member->ed25519, (char[65]){0}), rc,
            (sqlite3_errcode(db) & 255) == (rc & 255) ? sqlite3_errmsg(db) : sqlite3_errstr(rc)); return rc;
    }
    return SQLITE_OK;
}

/* Один SELECT сохраняет согласованность полей с вложенной проверкой подписанной группы устройств. */
int chat_member_rows_read(sqlite3* db, const char* ch, const uint8_t self[32], const uint8_t only_ed[32],
        struct chat_member_display** out, size_t* count) {
    if (out) *out = NULL;
    if (count) *count = 0;
    if (!db || !out || !count || !chat_channel_valid(ch)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ: invalid database/channel/output"); return SQLITE_MISUSE;
    }
    char sql[2304];
    int length = snprintf(sql, sizeof(sql),
        "SELECT p.ed25519_pubkey,COALESCE(n.name,''),COALESCE(p.local_nick,''),p.storage,p.deleted,p.source,length(p.adm_tags_sig),"
        "p.radio_muted,p.node_type,n.x25519_pubkey,"
        "json_extract(NULLIF(p.adm_tags,''),'$.supernode'),json_extract(NULLIF(p.adm_tags,''),'$.admin'),"
        "json_extract(NULLIF(p.adm_tags,''),'$.moder'),json_extract(NULLIF(p.adm_tags,''),'$.verified'),"
        "json_extract(NULLIF(p.adm_tags,''),'$.storage'),json_extract(NULLIF(p.userinfo,''),'$.avatar_server'),"
        "json_extract(NULLIF(p.userinfo,''),'$.avatar_file'),s.record,"
        "(SELECT c.ed25519_pubkey FROM channels c WHERE c.channel_id='%s' AND c.group_type='chat' AND EXISTS("
        "SELECT 1 FROM group_admin_chain a WHERE a.group_id=c.ed25519_pubkey AND a.seq=1))"
        " FROM \"peers_%s\" p LEFT JOIN nodes n ON n.x25519_pubkey=p.x25519_pubkey AND n.ed25519_pubkey=p.ed25519_pubkey"
        " LEFT JOIN node_snapshots s ON s.x25519=p.x25519_pubkey AND s.node_id=p.node_id AND s.format=3 AND length(s.record)>0"
        " WHERE p.record_state=0 AND (p.admitted=1 OR p.source!=0 OR p.deleted!=0) %s ORDER BY p.ed25519_pubkey ASC",
        ch, ch, only_ed ? "AND p.ed25519_pubkey=?" : "");
    if (length < 0 || (size_t)length >= sizeof(sql)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ SQL exceeds buffer ch=%s bytes=%d", ch, length); return SQLITE_TOOBIG;
    }
    sqlite3_stmt* statement = NULL; const char* stage = "prepare";
    struct chat_member_display* members = NULL; size_t capacity = 0, used = 0;
    int rc = sqlite3_prepare_v2(db, sql, -1, &statement, NULL);
    if (rc == SQLITE_OK && only_ed) { stage = "bind Ed25519"; rc = sqlite3_bind_blob(statement, 1, only_ed, 32, SQLITE_STATIC); }
    sqlite3_stmt* addresses = NULL;
    if (rc == SQLITE_OK) {
        stage = "prepare addresses";
        rc = sqlite3_prepare_v2(db, "SELECT a.addr_type,a.nat_inbound,a.address_kind,a.config_type,a.family,a.address,a.nat_mapping,o.address"
            " FROM node_addresses a LEFT JOIN node_addresses o ON a.address_kind=0 AND o.address_kind=1 AND a.node_x=o.node_x"
            " AND a.socket_id=o.socket_id AND a.family=o.family AND a.protocol=o.protocol WHERE a.node_x=?", -1, &addresses, NULL);
    }
    if (rc == SQLITE_OK) stage = "step";
    if (rc == SQLITE_OK) while ((rc = sqlite3_step(statement)) == SQLITE_ROW) {
        stage = "row limit";
        if (used == UINT16_MAX) { rc = SQLITE_TOOBIG; break; }
        if (used == capacity) {
            capacity = capacity ? (capacity > UINT16_MAX / 2 ? UINT16_MAX : capacity * 2) : (only_ed ? 1 : 32);
            stage = "allocation";
            struct chat_member_display* next = u_realloc(members, capacity * sizeof(*members));
            if (!next) { rc = SQLITE_NOMEM; break; }
            members = next;
        }
        stage = "row fields/devgroup"; rc = read_member(db, statement, addresses, self, &members[used]);
        if (rc != SQLITE_OK) break;
        used++; stage = "step";
    }
    if (rc == SQLITE_DONE) rc = SQLITE_OK;
    int final = sqlite3_finalize(addresses);
    if (final != SQLITE_OK) { stage = "finalize addresses"; rc = final; }
    final = sqlite3_finalize(statement);
    if (final != SQLITE_OK) { stage = "finalize"; rc = final; }
    if (rc != SQLITE_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member READ failed ch=%s peer=%s stage=%s count=%zu rc=%d (%s): %s",
            ch, only_ed ? sc_public_key_hex(only_ed, (char[65]){0}) : "all", stage, used, rc, sqlite3_errstr(rc), sqlite3_errmsg(db)); u_free(members); return rc;
    }
    *out = members; *count = used;
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "member READ complete ch=%s peer=%s count=%zu", ch, only_ed ? sc_public_key_hex(only_ed, (char[65]){0}) : "all", used);
    return SQLITE_OK;
}
