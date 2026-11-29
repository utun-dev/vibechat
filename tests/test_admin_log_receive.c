#include "../src/group/admin_log_receive.h"
#include "../src/group/admin_state.h"
#include "../src/chat/member_sync.h"
#include "../src/db_schema.h"
#include "../src/transport_layer/secure_channel.h"
#include "../lib/debug_config.h"
#include <assert.h>
#include <string.h>

static void sql(sqlite3* db, const char* query) {
    int rc = sqlite3_exec(db, query, NULL, NULL, NULL);
    if (rc) DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin receive test SQL rc=%d: %s", rc, sqlite3_errmsg(db));
    assert(rc == SQLITE_OK);
}

static sqlite3* database(const uint8_t group[32], const uint8_t transport[32]) {
    sqlite3* db = NULL;
    assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
    sql(db, "PRAGMA foreign_keys=ON");
    assert(!db_schema_init(db));
    char hex[65], x[65];
    sc_public_key_hex(group, hex);
    sc_public_key_hex(transport, x);
    char* query = sqlite3_mprintf("INSERT INTO channels(channel_id,description_json,ed25519_pubkey,x25519_pubkey,signature)"
        " VALUES('%q','{\"name\":\"test\"}',X'%q',X'%q',zeroblob(64))", hex, hex, x);
    assert(query);
    sql(db, query);
    sqlite3_free(query);
    return db;
}

int main(void) {
    uint8_t group[32], group_seed[32], group_x[32], transport_secret[32], founder[32], founder_seed[32], founder_x[32];
    assert(sc_identity_generate(group_x, transport_secret, group, group_seed) == SC_OK);
    assert(sc_identity_generate(founder_x, transport_secret, founder, founder_seed) == SC_OK);
    uint8_t join_message[136], join_sig[64];
    assert(member_sync_build_join_msg(group_x, group, founder, founder_x, join_message, sizeof(join_message)) == sizeof(join_message));
    assert(sc_ed25519_sign(founder_seed, join_message, sizeof(join_message), join_sig) == SC_OK);
    sqlite3* source = database(group, group_x);
    sql(source, "BEGIN IMMEDIATE");
    assert(admin_state_create(source, group, group_seed, founder, join_sig, 1, "{\"name\":\"test\"}", NULL) == SQLITE_OK);
    struct admin_log_head tip, base = {0};
    assert(admin_log_head(source, group, &tip) == SQLITE_OK && tip.seq == 1);

    sqlite3* target = database(group, group_x);
    sql(target, "BEGIN IMMEDIATE");
    struct admin_log_receive* receive;
    assert(admin_log_receive_begin(group, &base, &tip, &receive) == SQLITE_OK);
    struct admin_log_cursor cursor = {.seq=1};
    uint8_t wire[64];
    size_t size = sizeof(wire);
    struct admin_log_cursor expected;
    assert(admin_log_page(source, group, &tip, cursor, wire, &size, &expected) == SQLITE_OK);
    assert(admin_log_receive_page(receive, wire, size, &cursor) == SQLITE_OK);
    assert(cursor.seq == expected.seq && cursor.offset == expected.offset);
    int changed = 1;
    assert(admin_log_receive_commit(target, receive, &changed) == SQLITE_MISUSE && !changed);
    struct admin_log_head head;
    assert(admin_log_head(target, group, &head) == SQLITE_OK && !head.seq);

    wire[7]++;
    assert(admin_log_receive_page(receive, wire, size, &cursor) == SQLITE_MISMATCH);
    admin_log_receive_free(receive);
    assert(admin_log_receive_begin(group, &base, &tip, &receive) == SQLITE_OK);
    cursor = (struct admin_log_cursor){.seq=1};
    while (cursor.seq <= tip.seq) {
        size = sizeof(wire);
        assert(admin_log_page(source, group, &tip, cursor, wire, &size, &expected) == SQLITE_OK);
        assert(admin_log_receive_page(receive, wire, size, &cursor) == SQLITE_OK);
        assert(cursor.seq == expected.seq && cursor.offset == expected.offset);
    }
    assert(admin_log_receive_commit(target, receive, &changed) == SQLITE_OK && changed);
    assert(admin_log_receive_commit(target, receive, &changed) == SQLITE_OK && !changed);
    assert(admin_log_head(target, group, &head) == SQLITE_OK && head.seq == tip.seq && !memcmp(head.signature, tip.signature, 64));
    struct admin_member_state state;
    assert(admin_state_member(target, group, founder, &state) == SQLITE_OK && state.active && state.verified);
    admin_log_receive_free(receive);

    uint8_t guest[32], guest_seed[32], guest_x[32];
    assert(sc_identity_generate(guest_x, transport_secret, guest, guest_seed) == SC_OK);
    struct admin_join_consent consent = {.attempt=1};
    struct admin_log_head superseded;
    base = head;
    assert(admin_join_consent_sign(group, founder, guest, guest_seed, &consent) == SQLITE_OK);
    assert(admin_state_join_write(source, group, founder, founder_seed, guest, &consent, 2, &superseded, &changed) == SQLITE_OK && changed);
    consent.attempt++;
    assert(admin_join_consent_sign(group, founder, guest, guest_seed, &consent) == SQLITE_OK);
    assert(admin_state_join_write(source, group, founder, founder_seed, guest, &consent, 3, &tip, &changed) == SQLITE_OK && changed);
    assert(admin_log_receive_begin(group, &base, &tip, &receive) == SQLITE_OK);
    cursor = (struct admin_log_cursor){.seq=base.seq + 1};
    while (cursor.seq <= tip.seq) {
        size = sizeof(wire);
        assert(admin_log_page(source, group, &tip, cursor, wire, &size, &expected) == SQLITE_OK);
        assert(admin_log_receive_page(receive, wire, size, &cursor) == SQLITE_OK);
    }
    assert(admin_log_receive_join(target, receive, founder, guest, 1, &superseded, &changed) == SQLITE_AUTH && !changed);
    assert(admin_log_receive_join(target, receive, founder, guest, 2, &superseded, &changed) == SQLITE_AUTH && !changed);
    assert(admin_log_head(target, group, &head) == SQLITE_OK && head.seq == base.seq && !memcmp(head.signature, base.signature, 64));
    assert(admin_state_member(target, group, guest, &state) == SQLITE_OK && !state.active);
    assert(admin_log_receive_join(target, receive, founder, guest, 2, &tip, &changed) == SQLITE_OK && changed);
    assert(admin_log_receive_join(target, receive, founder, guest, 2, &tip, &changed) == SQLITE_OK && !changed);
    assert(admin_state_member(target, group, guest, &state) == SQLITE_OK && state.active && !memcmp(state.join, tip.signature, 64));
    admin_log_receive_free(receive);
    sql(target, "COMMIT");
    assert(sqlite3_close(target) == SQLITE_OK);
    sql(source, "COMMIT");
    assert(sqlite3_close(source) == SQLITE_OK);
    return 0;
}
