/* Проверяемый участник сетевого теста: JOIN эпохи 1, профиль версии 1 и корневая подпись группы. */
#ifndef TEST_MEMBERSHIP_H
#define TEST_MEMBERSHIP_H
#include "test_join_id.h"
#include <openssl/sha.h>
#include <openssl/rand.h>
#include "../lib/debug_config.h"
#include "chat/member_sync.h"
#include "chat/chat_channel.h"
#include "chat/group_info.h"
#include "chat/group_policy.h"
#include "group/admin_state.h"
#include "utun_instance.h"
#include "routing_layer/topo_node_sqlite.h"
#include "transport_layer/secure_channel.h"

/* Одна группа сетевого теста имеет свои ключи. Все её экземпляры получают одну копию публичных ключей. */
struct test_group_keys { struct SC_MYKEYS x; uint8_t ed[32], ed_private[32]; };
static inline int test_group_keys_generate(struct test_group_keys* keys) {
    return chat_channel_generate_keys(keys->x.public_key, keys->x.private_key, keys->ed, keys->ed_private);
}

/* После прямой SQL-инъекции теста опубликовать готовую проекцию без revalidate callbacks.
 * Production меняет состав через project/commit/publish; здесь намеренно проверяется
 * доступ при старой READY-сессии, отложенной передаче или искусственно испорченной строке. */
static inline int test_member_publish_access(struct UTUN_INSTANCE* inst, const char* channel) {
    struct group_policy_cache* snapshot = NULL;
    int rc = group_policy_snapshot_read(inst->topo_sqlite_db, channel, &snapshot);
    if (rc != SQLITE_OK) return -1;
    group_policy_snapshot_publish(inst, snapshot); return 0;
}

/* Подписать исходный JSON группы тем же форматом, который используется в JOIN и MEMBERS. */
static inline int test_group_signature(const char* channel, const char* name, const uint8_t owner[32], const uint8_t x[32],
    const uint8_t ed[32], const uint8_t private[32], uint8_t signature[64]) {
    char json[GROUP_INFO_MAX + 1]; uint8_t body[GROUP_INFO_MESSAGE_MAX];
    if (group_info_initial(name, json)) return -1;
    int size = group_info_message(channel, json, owner, x, ed, body, sizeof(body));
    if (size < 0 || sc_ed25519_sign(private, body, (size_t)size, signature) != SC_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEMBER_SYNC, "test group description signing failed channel=%s", channel); return -1;
    }
    return 0;
}

/* Подписать вступление с известными ключами до добавления профиля в сетевой фикстуре. */
static inline int test_admin_admit_member(sqlite3* db, const char* channel, const uint8_t group_seed[32],
    const uint8_t member[32], const uint8_t member_seed[32], uint64_t timestamp) {
    uint8_t group[32];
    if (sc_hex_to_binary(channel, group, sizeof(group))) return SQLITE_MISMATCH;
    struct admin_join_consent consent = {.attempt=1};
    struct admin_log_head join;
    int changed, own = sqlite3_get_autocommit(db);
    int rc = admin_join_consent_sign(group, group, member, member_seed, &consent);
    if (!rc && own) rc = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
    if (!rc) rc = admin_state_join_write(db, group, group, group_seed, member, &consent, timestamp, &join, &changed);
    if (!rc && !changed) rc = SQLITE_CONSTRAINT;
    if (!rc && own) rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
    if (rc && own && !sqlite3_get_autocommit(db)) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return rc;
}

/* Тиражировать genesis, созданный обычной командой на первом узле, и добавить одинаковые JOIN. */
static inline int test_copy_group_admissions(struct UTUN_INSTANCE* const* nodes, size_t count, const char* channel,
    const uint8_t group[32], const uint8_t group_seed[32]) {
    uint8_t bytes[ADMIN_LOG_FRAME_MAX];
    size_t size = sizeof(bytes);
    int rc = admin_log_get(nodes[0]->topo_sqlite_db, group, 1, bytes, &size);
    const struct admin_log_frame genesis = {bytes,size};
    for (size_t dst = 0; !rc && dst < count; dst++) {
        sqlite3* db = nodes[dst]->topo_sqlite_db;
        rc = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
        int changed;
        if (!rc && dst) rc = admin_state_update(db, group, 0, &genesis, 1, &changed);
        for (size_t member = 1; !rc && member < count; member++)
            rc = test_admin_admit_member(db, channel, group_seed, nodes[member]->my_ed25519_pubkey, nodes[member]->my_ed25519_privkey, member + 1);
        if (!rc) rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
        if (rc && !sqlite3_get_autocommit(db)) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    }
    return rc;
}

/* Сформировать одинаковую подписанную ветку допусков на всех узлах сетевого теста. */
static inline int test_group_admin_chain(sqlite3* db, const char* name, const uint8_t x[32], const uint8_t ed[32],
    const uint8_t seed[32], struct UTUN_INSTANCE* const* members, size_t count, uint64_t timestamp) {
    uint8_t body[MEMBER_JOIN_MSG_SIZE], join_sig[64];
    char description[GROUP_INFO_MAX + 1];
    struct UTUN_INSTANCE* founder = members[0];
    if (group_info_initial(name, description) ||
        member_sync_build_join_msg(x, ed, founder->my_ed25519_pubkey, founder->my_keys.public_key, body, sizeof(body)) != sizeof(body) ||
        sc_ed25519_sign(founder->my_ed25519_privkey, body, sizeof(body), join_sig) != SC_OK) return -1;
    int rc = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
    if (rc) return -1;
    rc = admin_state_create(db, ed, seed, founder->my_ed25519_pubkey, join_sig, timestamp, description, NULL);
    for (size_t i = 1; !rc && i < count; i++) {
        struct admin_join_consent consent = {.attempt=1};
        struct admin_log_head join;
        int changed;
        rc = admin_join_consent_sign(ed, ed, members[i]->my_ed25519_pubkey, members[i]->my_ed25519_privkey, &consent);
        if (!rc) rc = admin_state_join_write(db, ed, ed, seed, members[i]->my_ed25519_pubkey, &consent, timestamp + i, &join, &changed);
        if (!rc && !changed) rc = SQLITE_CONSTRAINT;
    }
    if (!rc) rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
    if (!rc) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_MEMBER_SYNC, "test group admin chain failed rc=%d: %s", rc, sqlite3_errmsg(db));
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return -1;
}

/* Подписать профиль тем же production codec, что использует автор;0/-1. */
static int test_member_profile(const uint8_t private[32], const uint8_t join_id[32], uint64_t version,
    const char* info, uint8_t signature[64]) {
    uint8_t body[MS_USERINFO_MAX + 73];
    int size = member_sync_build_update_msg(join_id, version, info, body, sizeof(body));
    if (size < 0 || sc_ed25519_sign(private, body, (size_t)size, signature) != SC_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEMBER_SYNC, "test membership: profile signing failed version=%llu", (unsigned long long)version);
        return -1;
    }
    return 0;
}

static int test_member_seed(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t x[32], const uint8_t ed[32],
    const uint8_t private[32], const uint8_t group_private[32], const char* info, const char* tags, const uint8_t* tags_sig) {
    uint8_t gx[32], ged[32], body[MS_USERINFO_MAX + 128], join[64], update[64], tree[64];
    uint64_t id = sc_derive_node_id_from_pubkey(x);
    if (topo_node_sqlite_channel_get(inst->topo_sqlite_db, channel, NULL, 0, NULL, gx, ged, NULL)) return -1;
    int size = member_sync_build_join_msg(gx, ged, ed, x, body, sizeof(body));
    if (size < 0 || sc_ed25519_sign(private, body, size, join) != SC_OK ||
        member_sync_sign_join(group_private, channel, NULL, x, ed, TEST_JOIN_ID(gx, ged, ed, x), 1, tree)) return -1;
    size = member_sync_build_update_msg(TEST_JOIN_ID(gx, ged, ed, x), 1, info, body, sizeof(body));
    if (size < 0 || sc_ed25519_sign(private, body, size, update) != SC_OK) return -1;
    return member_sync_put(inst, channel, x, ed, join, 1, update, 1, info, tags, tags_sig, 0, 0, tree);
}
#endif
