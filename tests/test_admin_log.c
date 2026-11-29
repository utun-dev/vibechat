#include "../src/group/admin_log.h"
#include "../src/group/admin_state.h"
#include "../src/group/member_log.h"
#include "../src/db_schema.h"
#include "../src/chat/member_sync.h"
#include "../src/transport_layer/secure_channel.h"
#include "../lib/debug_config.h"
#include <assert.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>

struct test_frame {
    uint8_t bytes[2048];
    struct admin_log_frame frame;
    struct admin_log_record record;
};

static void sql(sqlite3* db, const char* query) {
    int rc = sqlite3_exec(db, query, NULL, NULL, NULL);
    if (rc) DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log test SQL rc=%d: %s", rc, sqlite3_errmsg(db));
    assert(rc == SQLITE_OK);
}

static int project(sqlite3* db, const struct admin_log_record* r, void* context) {
    sqlite3_stmt* stmt = NULL;
    assert(sqlite3_prepare_v2(db, "INSERT INTO projection VALUES(?1,?2)", -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_bind_int64(stmt, 1, (sqlite3_int64)r->seq) == SQLITE_OK);
    assert(sqlite3_bind_blob(stmt, 2, r->signature, 64, SQLITE_STATIC) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_DONE && sqlite3_finalize(stmt) == SQLITE_OK);
    return r->seq == *(uint64_t*)context ? SQLITE_AUTH : SQLITE_OK;
}

static int undo(sqlite3* db, const struct admin_log_record* r, void* context) {
    (void)context;
    sqlite3_stmt* stmt = NULL;
    assert(sqlite3_prepare_v2(db, "DELETE FROM projection WHERE seq=? AND signature=?", -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_bind_int64(stmt, 1, (sqlite3_int64)r->seq) == SQLITE_OK);
    assert(sqlite3_bind_blob(stmt, 2, r->signature, 64, SQLITE_STATIC) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1 && sqlite3_finalize(stmt) == SQLITE_OK);
    return SQLITE_OK;
}

static void key_from_seed(const uint8_t seed[32], uint8_t public_key[32]) {
    uint8_t x[32], secret[32];
    assert(sc_identity_from_seed(seed, x, secret, public_key) == SC_OK);
}

static void make_subject_frame_at(struct test_frame* out, const uint8_t group[32], const uint8_t seed[32],
    const struct test_frame* previous, enum admin_log_action action, const char* json, const uint8_t* subject, const struct member_log_record* cut) {
    struct admin_log_record record = {
        .seq = previous ? previous->record.seq + 1 : 1, .timestamp = 10,
        .prev_seq = previous ? previous->record.seq : 0, .action = action, .body = (const uint8_t*)json, .body_size = strlen(json)
    };
    if (action == ADMIN_LOG_BEGIN) record.tx_start = record.seq;
    else if (previous && previous->record.action != ADMIN_LOG_END) record.tx_start = previous->record.tx_start;
    memcpy(record.group, group, 32);
    if (subject) memcpy(record.subject, subject, 32);
    if (cut) { record.cut_seq = cut->seq; memcpy(record.cut_hash, cut->hash, 32); }
    key_from_seed(seed, record.signer);
    if (previous) memcpy(record.prev_signature, previous->record.signature, 64);
    size_t size = sizeof(out->bytes);
    assert(admin_log_sign(&record, seed, out->bytes, &size) == SQLITE_OK);
    out->frame = (struct admin_log_frame){out->bytes, size};
    assert(admin_log_decode(&out->frame, group, &out->record) == SQLITE_OK);
}

static void make_subject_frame(struct test_frame* out, const uint8_t group[32], const uint8_t seed[32],
    const struct test_frame* previous, enum admin_log_action action, const char* json, const uint8_t* subject) {
    make_subject_frame_at(out, group, seed, previous, action, json, subject, NULL);
}

static void make_frame(struct test_frame* out, const uint8_t group[32], const uint8_t seed[32],
    const struct test_frame* previous, enum admin_log_action action, const char* json) {
    make_subject_frame(out, group, seed, previous, action, json, NULL);
}

static sqlite3* database(const uint8_t group[32]) {
    sqlite3* db = NULL;
    assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
    assert(!db_schema_init(db));
    sql(db, "PRAGMA foreign_keys=ON; CREATE TABLE projection(seq INTEGER PRIMARY KEY,signature BLOB NOT NULL)");
    uint8_t group_x[32];
    assert(sc_identity_public_x("test group", group, group_x) == SC_OK);
    char channel[65], x[65];
    sc_public_key_hex(group, channel);
    sc_public_key_hex(group_x, x);
    char* insert = sqlite3_mprintf("INSERT INTO channels(channel_id,description_json,x25519_pubkey,ed25519_pubkey,signature)"
        " VALUES('%q','{\"name\":\"Test\",\"group_type\":\"chat\"}',x'%q',x'%q',zeroblob(64))", channel,x,channel);
    assert(insert);
    sql(db, insert);
    sqlite3_free(insert);
    return db;
}

static void identity_join(const uint8_t seed[32], const uint8_t group[32], const uint8_t ed[32], uint8_t signature[64]) {
    uint8_t group_x[32], member_x[32], message[136];
    assert(sc_identity_public_x("test group", group, group_x) == SC_OK);
    assert(sc_identity_public_x("test member", ed, member_x) == SC_OK);
    assert(member_sync_build_join_msg(group_x, group, ed, member_x, message, sizeof(message)) == sizeof(message));
    assert(sc_ed25519_sign(seed, message, sizeof(message), signature) == SC_OK);
}

static void format_hex(const uint8_t* bytes, size_t size, char* out) {
    const char* digits = "0123456789abcdef";
    for (size_t i = 0; i < size; i++) {
        out[i*2] = digits[bytes[i] >> 4];
        out[i*2+1] = digits[bytes[i] & 15];
    }
    out[size * 2] = 0;
}

static struct admin_log_frame member_frame(uint8_t wire[512], const uint8_t group[32], const uint8_t member[32],
    const uint8_t seed[32], const char* payload) {
    struct member_log_record record = {.seq=1,.time_us=1,.body=(const uint8_t*)payload,.body_size=strlen(payload)};
    memcpy(record.group_ed, group, 32);
    memcpy(record.member, member, 32);
    size_t size = 512;
    assert(!member_log_encode(&record, wire, &size));
    uint8_t hash[32];
    assert(EVP_Digest(wire, size - 64, hash, NULL, EVP_sha256(), NULL) == 1);
    assert(sc_ed25519_sign(seed, hash, 32, wire + size - 64) == SC_OK);
    return (struct admin_log_frame){wire, size};
}

static void test_projection(const uint8_t group[32], const uint8_t group_seed[32],
    const uint8_t founder[32], const uint8_t founder_seed[32]) {
    sqlite3* db = database(group);
    sql(db, "BEGIN IMMEDIATE");
    uint8_t join_sig[64];
    identity_join(founder_seed, group, founder, join_sig);
    assert(admin_state_create(db, group, group_seed, founder, join_sig, 20, "{\"name\":\"test\",\"type\":\"chat\"}", NULL) == SQLITE_OK);
    struct admin_member_state state;
    assert(admin_state_member(db, group, founder, &state) == SQLITE_OK && state.active && state.owner_rights == ADMIN_RIGHT_ALL);

    struct test_frame genesis, join, grant, exclude, revoke, late;
    size_t size = sizeof(genesis.bytes);
    assert(admin_log_get(db, group, 1, genesis.bytes, &size) == SQLITE_OK);
    genesis.frame = (struct admin_log_frame){genesis.bytes,size};
    assert(admin_log_decode(&genesis.frame, group, &genesis.record) == SQLITE_OK);
    uint8_t next_ed[32], next_seed[32], next_x[32], next_private[32];
    assert(sc_identity_generate(next_x, next_private, next_ed, next_seed) == SC_OK);
    char hex[129], payload[170];
    struct admin_join_consent consent = {.attempt=UINT64_C(0xf102030405060708)};
    assert(admin_join_consent_sign(group, founder, next_ed, next_seed, &consent) == SQLITE_OK);
    assert(admin_join_consent_verify(group, group, next_ed, &consent) == SQLITE_AUTH);
    struct admin_log_head episode;
    int changed;
    assert(admin_state_join_write(db, group, founder, founder_seed, next_ed, &consent, 20, &episode, &changed) == SQLITE_OK && changed);
    assert(episode.seq == 2);
    size = sizeof(join.bytes);
    assert(admin_log_get(db, group, episode.seq, join.bytes, &size) == SQLITE_OK);
    join.frame = (struct admin_log_frame){join.bytes,size};
    assert(admin_log_decode(&join.frame, group, &join.record) == SQLITE_OK);
    assert(join.record.timestamp == genesis.record.timestamp && memcmp(join.record.signer, genesis.record.signer, 32));
    assert(admin_state_join_write(db, group, founder, founder_seed, next_ed, &consent, 3, &episode, &changed) == SQLITE_OK && !changed);
    assert(episode.seq == 2 && !memcmp(episode.signature, join.record.signature, 64));
    struct admin_join_consent misbound = consent;
    misbound.attempt++;
    assert(admin_state_join_write(db, group, founder, founder_seed, next_ed, &misbound, 3, &episode, &changed) == SQLITE_AUTH && !changed);
    assert(admin_state_member(db, group, next_ed, &state) == SQLITE_OK && state.active && !state.owner_rights);

    snprintf(payload, sizeof(payload), "{\"grant\":%u}", ADMIN_RIGHT_EXCLUDE | ADMIN_RIGHT_ADD_ADMIN);
    make_subject_frame(&grant, group, group_seed, &join, ADMIN_LOG_ADMIN_RIGHTS, payload, next_ed);
    assert(grant.record.timestamp < join.record.timestamp && memcmp(grant.record.signer, join.record.signer, 32));
    assert(admin_state_update(db, group, 2, &grant.frame, 1, &changed) == SQLITE_OK && changed);
    assert(admin_state_member(db, group, founder, &state) == SQLITE_OK && state.active && !state.banned);
    assert(admin_state_member(db, group, next_ed, &state) == SQLITE_OK && state.active && !state.banned);
    format_hex(genesis.record.signature, 64, hex);
    snprintf(payload, sizeof(payload), "{\"join\":\"%s\"}", hex);
    make_subject_frame(&exclude, group, next_seed, &grant, ADMIN_LOG_EXCLUDE, payload, founder);
    assert(admin_state_update(db, group, 3, &exclude.frame, 1, &changed) == SQLITE_OK && changed);
    assert(admin_state_member(db, group, founder, &state) == SQLITE_OK && !state.active);

    char revoke_body[40];
    snprintf(revoke_body, sizeof(revoke_body), "{\"revoke\":%u}", ADMIN_RIGHT_EXCLUDE);
    make_subject_frame(&revoke, group, group_seed, &grant, ADMIN_LOG_ADMIN_RIGHTS, revoke_body, next_ed);
    assert(admin_state_update(db, group, 3, &revoke.frame, 1, &changed) == SQLITE_OK && changed);
    assert(admin_state_replay(db, group, founder, founder_seed, 11, &changed) == SQLITE_OK && !changed);
    assert(admin_state_member(db, group, founder, &state) == SQLITE_OK && state.active);
    make_subject_frame(&late, group, next_seed, &revoke, ADMIN_LOG_EXCLUDE, payload, founder);
    assert(admin_state_update(db, group, 4, &late.frame, 1, &changed) == SQLITE_AUTH && !changed);
    assert(admin_state_member(db, group, founder, &state) == SQLITE_OK && state.active);
    uint8_t left[512], right[512];
    struct admin_log_frame first = member_frame(left, group, next_ed, next_seed, "first");
    struct admin_log_frame second = member_frame(right, group, next_ed, next_seed, "second");
    uint64_t invalid_from;
    assert(admin_log_verify_member_proof(group, next_ed, ADMIN_LOG_PROOF_FORK, NULL, &first, &second, &invalid_from) == SQLITE_OK);
    assert(invalid_from == 1);
    char first_hex[1025], second_hex[1025], proof_body[1200];
    format_hex(first.data, first.size, first_hex);
    format_hex(second.data, second.size, second_hex);
    int written = snprintf(proof_body, sizeof(proof_body), "{\"kind\":%d,\"first\":\"%s\",\"second\":\"%s\"}",
        ADMIN_LOG_PROOF_FORK, first_hex, second_hex);
    assert(written > 0 && (size_t)written < sizeof(proof_body));
    struct test_frame proof;
    make_subject_frame(&proof, group, founder_seed, &revoke, ADMIN_LOG_PROOF, proof_body, next_ed);
    assert(admin_state_update(db, group, 4, &proof.frame, 1, &changed) == SQLITE_OK && changed);
    assert(admin_state_member(db, group, next_ed, &state) == SQLITE_OK && state.banned && !state.active && state.invalid_from == 1);
    struct test_frame winning;
    make_frame(&winning, group, group_seed, &revoke, ADMIN_LOG_POLICY, "{\"flags\":12}");
    assert(admin_state_update(db, group, 4, &winning.frame, 1, &changed) == SQLITE_OK && changed);
    assert(admin_state_member(db, group, next_ed, &state) == SQLITE_OK && !state.banned && state.active);
    assert(admin_state_replay(db, group, founder, founder_seed, 12, &changed) == SQLITE_OK && changed);
    assert(admin_state_replay(db, group, founder, founder_seed, 13, &changed) == SQLITE_OK && !changed);
    assert(admin_state_member(db, group, next_ed, &state) == SQLITE_OK && state.banned && !state.active && state.invalid_from == 1);
    consent.attempt++;
    assert(admin_join_consent_sign(group, group, next_ed, next_seed, &consent) == SQLITE_OK);
    assert(admin_state_join_write(db, group, group, group_seed, next_ed, &consent, 6, &episode, &changed) == SQLITE_AUTH && !changed);
    sql(db, "COMMIT");
    assert(sqlite3_close(db) == SQLITE_OK);
    puts("PASS main journal accepts equal and decreasing timestamps from different signers");
}

static void test_join_episodes(const uint8_t group[32], const uint8_t group_seed[32], const uint8_t founder[32],
    const uint8_t founder_seed[32]) {
    sqlite3* db = database(group);
    sql(db, "BEGIN IMMEDIATE");
    uint8_t founder_signature[64], guest[32], guest_seed[32], guest_x[32], guest_x_private[32];
    identity_join(founder_seed, group, founder, founder_signature);
    assert(admin_state_create(db, group, group_seed, founder, founder_signature, 1, "{\"name\":\"test\"}", NULL) == SQLITE_OK);
    assert(sc_identity_generate(guest_x, guest_x_private, guest, guest_seed) == SC_OK);
    struct admin_join_consent first = {.attempt=11}, second = {.attempt=12};
    assert(admin_join_consent_sign(group, founder, guest, guest_seed, &first) == SQLITE_OK);
    assert(admin_join_consent_sign(group, founder, guest, guest_seed, &second) == SQLITE_OK);
    struct admin_log_head a, b;
    int changed;
    assert(admin_state_join_write(db, group, founder, founder_seed, guest, &first, 2, &a, &changed) == SQLITE_OK && changed);
    assert(admin_state_join_write(db, group, founder, founder_seed, guest, &second, 3, &b, &changed) == SQLITE_OK && changed);
    assert(a.seq == 2 && b.seq == 3 && memcmp(a.signature, b.signature, 64));
    assert(admin_state_join_write(db, group, founder, founder_seed, guest, &first, 4, &a, &changed) == SQLITE_AUTH && !changed);
    struct test_frame genesis, joined, duplicate, exclude, winning;
    size_t size = sizeof(genesis.bytes);
    assert(admin_log_get(db, group, 1, genesis.bytes, &size) == SQLITE_OK);
    genesis.frame = (struct admin_log_frame){genesis.bytes, size};
    assert(admin_log_decode(&genesis.frame, group, &genesis.record) == SQLITE_OK);
    size = sizeof(joined.bytes);
    assert(admin_log_get(db, group, b.seq, joined.bytes, &size) == SQLITE_OK);
    joined.frame = (struct admin_log_frame){joined.bytes, size};
    assert(admin_log_decode(&joined.frame, group, &joined.record) == SQLITE_OK);
    char hex[129], body[192];
    snprintf(body, sizeof(body), "%.*s", (int)joined.record.body_size, (const char*)joined.record.body);
    make_subject_frame(&duplicate, group, founder_seed, &joined, ADMIN_LOG_JOIN, body, guest);
    assert(admin_state_update(db, group, 3, &duplicate.frame, 1, &changed) == SQLITE_CONSTRAINT && !changed);
    format_hex(b.signature, 64, hex);
    snprintf(body, sizeof(body), "{\"join\":\"%s\"}", hex);
    make_subject_frame(&exclude, group, group_seed, &joined, ADMIN_LOG_EXCLUDE, body, guest);
    assert(admin_state_update(db, group, 3, &exclude.frame, 1, &changed) == SQLITE_OK && changed);
    assert(admin_state_join_write(db, group, founder, founder_seed, guest, &second, 5, &b, &changed) == SQLITE_AUTH && !changed);
    second.attempt++;
    assert(admin_join_consent_sign(group, founder, guest, guest_seed, &second) == SQLITE_OK);
    assert(admin_state_join_write(db, group, founder, founder_seed, guest, &second, 6, &b, &changed) == SQLITE_OK && changed && b.seq == 5);
    make_frame(&winning, group, group_seed, &genesis, ADMIN_LOG_POLICY, "{\"flags\":12}");
    assert(admin_state_update(db, group, 1, &winning.frame, 1, &changed) == SQLITE_OK && changed);
    assert(admin_state_join_write(db, group, founder, founder_seed, guest, &first, 7, &a, &changed) == SQLITE_OK && changed && a.seq == 3);

    uint8_t departure[ADMIN_LEAVE_WIRE_SIZE], applied[2 * ADMIN_LEAVE_WIRE_SIZE + 384];
    assert(admin_state_leave_sign(db, group, guest, guest_seed, 8, departure) == SQLITE_OK);
    assert(admin_state_invite_write(db, group, group_seed, guest, 9, 1, &changed) == SQLITE_OK && changed);
    assert(admin_state_leave_write(db, group, guest, founder, founder_seed, 10, departure, &changed) == SQLITE_OK && changed);
    assert(admin_state_leave_write(db, group, guest, founder, founder_seed, 11, departure, &changed) == SQLITE_OK && !changed);
    size = sizeof(applied);
    assert(admin_log_get(db, group, 5, applied, &size) == SQLITE_OK);
    struct admin_log_record transferred;
    assert(admin_log_decode(&(struct admin_log_frame){applied, size}, group, &transferred) == SQLITE_OK);
    char original_hex[2 * ADMIN_LEAVE_WIRE_SIZE + 1];
    format_hex(departure, sizeof(departure), original_hex);
    assert(transferred.action == ADMIN_LOG_TRANSFER && transferred.body_size == strlen(original_hex) + 13 &&
        !memcmp(transferred.body + 11, original_hex, strlen(original_hex)));
    struct admin_member_state current;
    assert(admin_state_member(db, group, guest, &current) == SQLITE_OK && !current.active);
    struct admin_join_consent fresh = {.attempt=15};
    assert(admin_join_consent_sign(group, founder, guest, guest_seed, &fresh) == SQLITE_OK);
    assert(admin_state_join_write(db, group, founder, founder_seed, guest, &fresh, 12, &b, &changed) == SQLITE_OK && changed && b.seq == 6);
    assert(admin_state_leave_write(db, group, guest, founder, founder_seed, 13, departure, &changed) == SQLITE_OK && !changed);
    assert(admin_state_member(db, group, guest, &current) == SQLITE_OK && current.active);
    sql(db, "COMMIT");
    assert(sqlite3_close(db) == SQLITE_OK);
}

static void expect_head(sqlite3* db, const uint8_t group[32], const struct test_frame* expected) {
    struct admin_log_head head;
    assert(admin_log_head(db, group, &head) == SQLITE_OK);
    assert(head.seq == expected->record.seq && !memcmp(head.signature, expected->record.signature, 64));
    uint8_t wire[sizeof(expected->bytes)];
    size_t size = sizeof(wire);
    assert(admin_log_get(db, group, head.seq, wire, &size) == SQLITE_OK);
    assert(size == expected->frame.size && !memcmp(wire, expected->frame.data, size));
    sqlite3_stmt* stmt = NULL;
    assert(sqlite3_prepare_v2(db, "SELECT seq,signature FROM projection ORDER BY seq DESC LIMIT 1", -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW && (uint64_t)sqlite3_column_int64(stmt, 0) == head.seq);
    assert(sqlite3_column_bytes(stmt, 1) == 64 && !memcmp(sqlite3_column_blob(stmt, 1), head.signature, 64));
    assert(sqlite3_finalize(stmt) == SQLITE_OK);
}

static void read_frame(sqlite3* db, const uint8_t group[32], uint64_t seq, struct test_frame* frame) {
    size_t size = sizeof(frame->bytes);
    assert(admin_log_get(db, group, seq, frame->bytes, &size) == SQLITE_OK);
    frame->frame = (struct admin_log_frame){frame->bytes,size};
    assert(admin_log_decode(&frame->frame, group, &frame->record) == SQLITE_OK);
}

static struct admin_log_head join_member(sqlite3* db, const uint8_t group[32], const uint8_t founder[32], const uint8_t founder_seed[32],
    const uint8_t member[32], const uint8_t seed[32], uint64_t attempt) {
    struct admin_join_consent consent = {.attempt=attempt};
    struct admin_log_head join;
    int changed = 0;
    assert(admin_join_consent_sign(group, founder, member, seed, &consent) == SQLITE_OK);
    assert(admin_state_join_write(db, group, founder, founder_seed, member, &consent, 10, &join, &changed) == SQLITE_OK && changed);
    return join;
}

static void test_replay_forks(const uint8_t group[32], const uint8_t group_seed[32], const uint8_t founder[32], const uint8_t founder_seed[32]) {
    enum { SINGLE, PURE, STALE, MIXED, DEFERRED };
    uint8_t ed[3][32], seed[3][32], x[32], secret[32];
    for (unsigned i = 0; i < 3; i++) assert(sc_identity_generate(x, secret, ed[i], seed[i]) == SC_OK);
    for (int scenario = SINGLE; scenario <= DEFERRED; scenario++) {
        sqlite3* db = database(group);
        sql(db, "BEGIN IMMEDIATE");
        uint8_t genesis[64];
        identity_join(founder_seed, group, founder, genesis);
        assert(admin_state_create(db, group, group_seed, founder, genesis, 1, "{\"name\":\"replay\"}", NULL) == SQLITE_OK);
        struct admin_log_head episodes[3];
        char payload[3][140];
        for (unsigned i = 0; i < 3; i++) {
            episodes[i] = join_member(db, group, founder, founder_seed, ed[i], seed[i], i + 1);
            char hex[129];
            format_hex(episodes[i].signature, 64, hex);
            snprintf(payload[i], sizeof(payload[i]), "{\"join\":\"%s\"}", hex);
        }
        struct test_frame last_join, grant, winner, loss[4];
        read_frame(db, group, episodes[2].seq, &last_join);
        char rights[40];
        snprintf(rights, sizeof(rights), "{\"grant\":%u}", ADMIN_RIGHT_EXCLUDE | ADMIN_RIGHT_VERIFY);
        make_subject_frame(&grant, group, group_seed, &last_join, ADMIN_LOG_ADMIN_RIGHTS, rights, ed[0]);
        int changed = 0;
        assert(admin_state_update(db, group, last_join.record.seq, &grant.frame, 1, &changed) == SQLITE_OK && changed);
        uint64_t base = grant.record.seq;
        size_t count = 1;
        if (scenario == SINGLE) make_subject_frame(&loss[0], group, seed[0], &grant, ADMIN_LOG_EXCLUDE, payload[1], ed[1]);
        else if (scenario == DEFERRED) make_subject_frame(&loss[0], group, seed[1], &grant, ADMIN_LOG_LEAVE, payload[1], ed[1]);
        else {
            make_frame(&loss[0], group, seed[0], &grant, ADMIN_LOG_BEGIN, "{}");
            make_subject_frame(&loss[1], group, seed[0], &loss[0], ADMIN_LOG_EXCLUDE, payload[1], ed[1]);
            make_subject_frame(&loss[2], group, seed[0], &loss[1], scenario == MIXED ? ADMIN_LOG_MEMBER_FLAGS : ADMIN_LOG_EXCLUDE,
                scenario == MIXED ? "{\"verified\":1}" : payload[2], ed[2]);
            make_frame(&loss[3], group, seed[0], &loss[2], ADMIN_LOG_END, "{}");
            count = 4;
        }
        struct admin_log_frame frames[4];
        for (size_t i = 0; i < count; i++) frames[i] = loss[i].frame;
        assert(admin_state_update(db, group, base, frames, count, &changed) == SQLITE_OK && changed);
        make_subject_frame(&winner, group, group_seed, &grant, scenario == DEFERRED ? ADMIN_LOG_EXCLUDE : ADMIN_LOG_POLICY,
            scenario == DEFERRED ? payload[0] : "{\"flags\":12}", scenario == DEFERRED ? ed[0] : NULL);
        assert(admin_state_update(db, group, base, &winner.frame, 1, &changed) == SQLITE_OK && changed);

        if (count > 1) {
            char hex[1200], body[1220];
            assert(loss[1].frame.size * 2 < sizeof(hex));
            format_hex(loss[1].bytes, loss[1].frame.size, hex);
            snprintf(body, sizeof(body), "{\"record\":\"%s\"}", hex);
            struct test_frame extracted;
            make_subject_frame(&extracted, group, founder_seed, &winner, ADMIN_LOG_TRANSFER, body, ed[1]);
            assert(admin_state_update(db, group, base + 1, &extracted.frame, 1, &changed) == SQLITE_CONSTRAINT && !changed);
        }
        if (scenario == STALE) join_member(db, group, founder, founder_seed, ed[2], seed[2], 20);
        const uint8_t* witness = founder;
        const uint8_t* witness_seed = founder_seed;
        if (scenario == DEFERRED) {
            witness = ed[0]; witness_seed = seed[0];
            assert(admin_state_replay(db, group, witness, witness_seed, 11, &changed) == SQLITE_OK && !changed);
            struct admin_log_head deferred;
            assert(admin_log_head(db, group, &deferred) == SQLITE_OK && deferred.seq == winner.record.seq &&
                !memcmp(deferred.signature, winner.record.signature, 64));
            sql(db, "COMMIT");
            sql(db, "BEGIN IMMEDIATE");
            join_member(db, group, founder, founder_seed, ed[0], seed[0], 21);
        }
        int replaced = scenario != STALE && scenario != MIXED;
        assert(admin_state_replay(db, group, witness, witness_seed, 13, &changed) == SQLITE_OK && changed == replaced);
        assert(admin_state_replay(db, group, witness, witness_seed, 14, &changed) == SQLITE_OK && !changed);
        struct admin_member_state first, second;
        assert(admin_state_member(db, group, ed[1], &first) == SQLITE_OK && first.active == !replaced);
        assert(admin_state_member(db, group, ed[2], &second) == SQLITE_OK && second.active == (scenario != PURE));
        if (scenario == PURE) {
            struct test_frame transferred;
            read_frame(db, group, base + 3, &transferred);
            char hex[1200];
            format_hex(loss[1].bytes, loss[1].frame.size, hex);
            assert(transferred.record.action == ADMIN_LOG_TRANSFER && transferred.record.tx_start == base + 2 &&
                transferred.record.body_size == strlen(hex) + 13 && !memcmp(transferred.record.body + 11, hex, strlen(hex)));
        }
        sql(db, "COMMIT");
        assert(sqlite3_close(db) == SQLITE_OK);
    }
}

static void expect_fragmented_page(sqlite3* db, const uint8_t group[32], const struct test_frame* expected) {
    struct admin_log_head pin;
    assert(admin_log_head(db, group, &pin) == SQLITE_OK);
    struct admin_log_cursor cursor = {.seq=expected->record.seq};
    uint8_t result[sizeof(expected->bytes)];
    size_t received = 0;
    while (cursor.seq <= pin.seq) {
        uint8_t page[37];
        size_t size = sizeof(page);
        struct admin_log_cursor next;
        assert(admin_log_page(db, group, &pin, cursor, page, &size, &next) == SQLITE_OK);
        assert(size > 18 && page[17] == size - 18 && received + size - 18 <= sizeof(result));
        memcpy(result + received, page + 18, size - 18);
        received += size - 18;
        cursor = next;
    }
    assert(received == expected->frame.size && !memcmp(result, expected->bytes, received));
}

/* Длинный префикс с коротким изменением. Повторный расчёт проверяем по строкам модели и запросам поиска. */
static void test_long_tail(const uint8_t group[32], const uint8_t seed[32]) {
    enum { records = 100000, page = 128 };
    sqlite3* db = database(group);
    sql(db, "BEGIN IMMEDIATE");
    struct admin_log_projection projection = {.apply=project,.undo=undo};
    uint64_t never = 0;
    projection.context = &never;
    int changed;
    struct test_frame last;
    make_frame(&last, group, seed, NULL, ADMIN_LOG_GENESIS, "{}");
    assert(admin_log_update(db, group, 0, &last.frame, 1, &projection, &changed) == SQLITE_OK && changed);
    struct test_frame batch[page];
    struct admin_log_frame frames[page];
    for (uint64_t offset = 1; offset < records;) {
        size_t count = records - offset < page ? (size_t)(records - offset) : page;
        for (size_t i = 0; i < count; i++) {
            make_frame(&batch[i], group, seed, i ? &batch[i-1] : &last, ADMIN_LOG_POLICY, "{}");
            frames[i] = batch[i].frame;
        }
        assert(admin_log_update(db, group, offset, frames, count, &projection, &changed) == SQLITE_OK && changed);
        last.record = batch[count-1].record;
        offset += count;
    }
    struct admin_log_head remote, local;
    assert(admin_log_head(db, group, &local) == SQLITE_OK && local.seq == records);
    remote = local;
    remote.signature[0] ^= 1; /* Пир объявил другую голову с тем же номером. */
    struct admin_log_probe probe;
    assert(admin_log_probe_begin(db, group, &remote, &probe) == SQLITE_OK);
    unsigned queries = 0;
    while (probe.query) {
        uint64_t boundary;
        assert(admin_log_position(db, group, probe.query, &local, &boundary) == SQLITE_OK);
        if (probe.query == records) local = remote;
        assert(++queries <= 18 && admin_log_probe_reply(db, group, &probe, &local) == SQLITE_OK);
    }
    assert(probe.common == records - 1 && probe.different == records);
    sql(db, "COMMIT");
    assert(sqlite3_close(db) == SQLITE_OK);
    fprintf(stderr, "PASS admin journal: %d signed entries, search for final divergence in %u probes\n", records, queries);
}

static int retain_personal(void* context, const struct member_log_record* record) {
    (void)context;
    (void)record;
    return 0;
}

static void test_chat_grants(const uint8_t group[32], const uint8_t group_seed[32],
    const uint8_t founder[32], const uint8_t founder_seed[32]) {
    sqlite3* db = database(group);
    sql(db, "BEGIN IMMEDIATE");
    uint8_t signature[64], guest_seed[32], guest[32], old[32], renewed[32], edit[32];
    identity_join(founder_seed, group, founder, signature);
    assert(!admin_state_create(db, group, group_seed, founder, signature, 1, "{\"name\":\"grants\"}", NULL));
    const unsigned defaults = ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN;
    struct admin_log_head before_join;
    int changed;
    assert(!admin_state_policy_write(db, group, group_seed, 2, defaults | ADMIN_POLICY_VERIFIED_WRITE, &changed) && changed);
    assert(!admin_log_head(db, group, &before_join) && before_join.seq == 4); /* verified создатель не требует границы. */
    assert(!admin_state_policy_write(db, group, group_seed, 3, defaults, &changed) && changed);
    assert(!admin_log_head(db, group, &before_join) && before_join.seq == 7);
    uint8_t guest_x[32], guest_secret[32];
    assert(!sc_identity_generate(guest_x, guest_secret, guest, guest_seed));
    struct admin_join_consent consent = {.attempt=1};
    assert(!admin_join_consent_sign(group, group, guest, guest_seed, &consent));
    struct admin_log_head joined;
    assert(!admin_state_join_write(db, group, group, group_seed, guest, &consent, 2, &joined, &changed) && changed);
    char channel[65];
    sc_public_key_hex(group, channel);
    assert(!admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_WRITE, old));
    assert(!admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_EDIT, edit));
    static const uint8_t body[] = {1}, scope[32] = {11};
    struct member_log_record anchor;
    assert(!member_log_make(db, channel, guest, 100, scope, old, body, sizeof(body), guest_seed, &anchor));

    struct test_frame head, begin, cutoff, policy, end;
    size_t size = sizeof(head.bytes);
    assert(!admin_log_get(db, group, joined.seq, head.bytes, &size));
    head.frame = (struct admin_log_frame){head.bytes,size};
    assert(!admin_log_decode(&head.frame, group, &head.record));
    make_frame(&begin, group, group_seed, &head, ADMIN_LOG_BEGIN, "{}");
    make_frame(&policy, group, group_seed, &begin, ADMIN_LOG_POLICY, "{\"flags\":14}");
    make_frame(&end, group, group_seed, &policy, ADMIN_LOG_END, "{}");
    const struct admin_log_frame missing[] = {begin.frame, policy.frame, end.frame};
    assert(admin_state_update(db, group, head.record.seq, missing, 3, &changed) == SQLITE_CONSTRAINT && !changed);
    assert(!admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_WRITE, renewed) && !memcmp(old, renewed, 32));
    make_subject_frame_at(&cutoff, group, group_seed, &begin, ADMIN_LOG_CUTOFF, "{\"flags\":14}", guest, &anchor);
    make_frame(&policy, group, group_seed, &cutoff, ADMIN_LOG_POLICY, "{\"flags\":14}");
    make_frame(&end, group, group_seed, &policy, ADMIN_LOG_END, "{}");
    const struct admin_log_frame revoke[] = {begin.frame, cutoff.frame, policy.frame, end.frame};
    assert(!admin_state_update(db, group, head.record.seq, revoke, 4, &changed) && changed);
    assert(admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_WRITE, renewed) == SQLITE_AUTH);
    assert(admin_state_chat_authorized(db, channel, guest, ADMIN_CHAT_WRITE, 1, old) == 2);
    assert(!admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_EDIT, renewed) && !memcmp(edit, renewed, 32));
    assert(member_log_accept(db, &anchor, guest, retain_personal, NULL) == 1);
    assert(admin_state_chat_authorized(db, channel, guest, ADMIN_CHAT_WRITE, 1, old) == 1);
    assert(!admin_state_chat_authorized(db, channel, guest, ADMIN_CHAT_WRITE, 2, old));

    assert(!admin_state_policy_write(db, group, group_seed, 3, 0, &changed) && changed);
    struct admin_log_head committed;
    assert(!admin_log_head(db, group, &committed) && committed.seq == end.record.seq + 5);
    assert(admin_state_chat_grant(db, channel, founder, ADMIN_CHAT_EDIT, renewed) == SQLITE_AUTH);
    assert(admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_EDIT, renewed) == SQLITE_AUTH);
    assert(admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_DELETE, renewed) == SQLITE_AUTH);
    assert(!admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_WRITE, renewed) && memcmp(renewed, old, 32));
    assert(!admin_state_chat_authorized(db, channel, guest, ADMIN_CHAT_WRITE, 2, old));
    assert(!admin_state_chat_authorized(db, channel, guest, ADMIN_CHAT_WRITE, 1, renewed));
    assert(admin_state_chat_authorized(db, channel, guest, ADMIN_CHAT_WRITE, 2, renewed) == 1);
    assert(!admin_state_policy_write(db, group, group_seed, 4, ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN, &changed) && changed);
    assert(!admin_state_chat_grant(db, channel, guest, ADMIN_CHAT_EDIT, renewed) && memcmp(renewed, edit, 32));
    assert(!admin_state_chat_authorized(db, channel, guest, ADMIN_CHAT_EDIT, 2, edit));
    assert(admin_state_chat_authorized(db, channel, guest, ADMIN_CHAT_EDIT, 2, renewed) == 1);
    assert(!admin_state_policy_write(db, group, group_seed, 5, ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN, &changed) && !changed);
    sql(db, "COMMIT");
    assert(!sqlite3_close(db));
    puts("PASS signed CHAT grants: atomic policy, exact checkpoint, independent edit, and fresh grant after reissue");
}

static void test_initial_policy(const uint8_t group[32], const uint8_t group_seed[32],
    const uint8_t founder[32], const uint8_t founder_seed[32]) {
    const unsigned own_messages = ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN;
    const unsigned expected[] = {own_messages | ADMIN_POLICY_VERIFIED_WRITE,
        own_messages | ADMIN_POLICY_VERIFIED_INVITE, own_messages};
    char channel[65];
    sc_public_key_hex(group, channel);
    for (unsigned mode = 0; mode < sizeof(expected) / sizeof(expected[0]); mode++) {
        sqlite3 *source = database(group), *peer = database(group);
        uint8_t join_sig[64], guest[32], guest_seed[32], transport[32], transport_secret[32], grant[32];
        assert(sc_identity_generate(transport, transport_secret, guest, guest_seed) == SC_OK);
        identity_join(founder_seed, group, founder, join_sig);
        sql(source, "BEGIN IMMEDIATE");
        const unsigned* initial = mode == 2 ? NULL : &expected[mode];
        assert(!admin_state_create(source, group, group_seed, founder, join_sig, 1, "{\"name\":\"initial policy\"}", initial));
        sql(source, "COMMIT");

        struct test_frame genesis;
        size_t size = sizeof(genesis.bytes);
        assert(!admin_log_get(source, group, 1, genesis.bytes, &size));
        genesis.frame = (struct admin_log_frame){genesis.bytes, size};
        int changed = 0;
        sql(peer, "BEGIN IMMEDIATE");
        assert(!admin_state_update(peer, group, 0, &genesis.frame, 1, &changed) && changed);
        unsigned applied = 0;
        assert(!admin_state_policy(peer, group, &applied) && applied == expected[mode]);
        assert(!admin_state_invite_read(peer, group, founder));
        assert(!admin_state_chat_grant(peer, channel, founder, ADMIN_CHAT_WRITE, grant));

        struct admin_join_consent consent = {.attempt=1};
        struct admin_log_head joined;
        assert(!admin_join_consent_sign(group, group, guest, guest_seed, &consent));
        assert(!admin_state_join_write(peer, group, group, group_seed, guest, &consent, 2, &joined, &changed) && changed);
        assert(admin_state_invite_read(peer, group, guest) == SQLITE_AUTH);
        int want_write = applied & ADMIN_POLICY_VERIFIED_WRITE ? SQLITE_AUTH : SQLITE_OK;
        assert(admin_state_chat_grant(peer, channel, guest, ADMIN_CHAT_WRITE, grant) == want_write);
        assert(!admin_state_chat_member_flags_write(peer, group, group, group_seed, guest, 3, 1, -1, -1, &changed) && changed);
        assert(!admin_state_chat_grant(peer, channel, guest, ADMIN_CHAT_WRITE, grant));
        int want_invite = applied & ADMIN_POLICY_VERIFIED_INVITE ? SQLITE_OK : SQLITE_AUTH;
        assert(admin_state_invite_read(peer, group, guest) == want_invite);
        assert(!admin_state_rights_write(peer, group, group, group_seed, guest, 4, ADMIN_RIGHT_INVITE, 0, &changed) && changed);
        assert(!admin_state_invite_read(peer, group, guest));
        sql(peer, "COMMIT");
        assert(!sqlite3_close(peer));
        assert(!sqlite3_close(source));
    }
    puts("PASS genesis CHAT policy: signed defaults, selected options and old-record replay");
}

int main(int argc, char** argv) {
    uint8_t group_seed[32], member_seed[32], transport[32], transport_secret[32];
    uint8_t group[32], stranger[32];
    assert(sc_identity_generate(transport, transport_secret, group, group_seed) == SC_OK);
    assert(sc_identity_generate(transport, transport_secret, stranger, member_seed) == SC_OK);
    struct test_frame genesis, ordinary, begin, option_a, option_b, end_a, end_b, bad;
    make_frame(&genesis, group, group_seed, NULL, ADMIN_LOG_GENESIS, "{}");
    make_frame(&ordinary, group, member_seed, &genesis, ADMIN_LOG_JOIN, "{}");
    make_frame(&begin, group, group_seed, &genesis, ADMIN_LOG_BEGIN, "{}");
    make_frame(&option_a, group, group_seed, &begin, ADMIN_LOG_POLICY, "{\"allow\":true}");
    make_frame(&end_a, group, group_seed, &option_a, ADMIN_LOG_END, "{}");
    make_frame(&option_b, group, group_seed, &begin, ADMIN_LOG_POLICY, "{\"allow\":false}");
    make_frame(&end_b, group, group_seed, &option_b, ADMIN_LOG_END, "{}");
    struct admin_log_record decoded;
    assert(admin_log_decode(&genesis.frame, stranger, &decoded) == SQLITE_MISMATCH);
    uint8_t changed_wire[512];
    memcpy(changed_wire, genesis.bytes, genesis.frame.size);
    changed_wire[genesis.frame.size - 1] ^= 1;
    assert(admin_log_decode(&(struct admin_log_frame){changed_wire, genesis.frame.size}, group, &decoded) == SQLITE_AUTH);

    sqlite3* db = database(group);

    uint64_t reject_at = 0;
    struct admin_log_projection projection = {.apply=project,.undo=undo,.context=&reject_at};
    int changed = 0;
    struct admin_log_frame first[] = {genesis.frame, ordinary.frame};
    sql(db, "BEGIN IMMEDIATE");
    assert(admin_log_update(db, group, 0, first, 2, &projection, &changed) == SQLITE_OK && changed);
    expect_head(db, group, &ordinary);
    struct admin_log_frame a[] = {begin.frame, option_a.frame, end_a.frame}, b[] = {begin.frame, option_b.frame, end_b.frame};
    const int a_wins = admin_log_preference(&option_a.record, &option_b.record) > 0;
    struct admin_log_frame *better = a_wins ? a : b, *worse = a_wins ? b : a;
    const struct test_frame *better_end = a_wins ? &end_a : &end_b, *worse_end = a_wins ? &end_b : &end_a;
    assert(admin_log_update(db, group, 1, worse, 2, &projection, &changed) == SQLITE_CONSTRAINT && !changed);
    expect_head(db, group, &ordinary);
    assert(admin_log_update(db, group, 1, worse, 3, &projection, &changed) == SQLITE_OK && changed);
    expect_head(db, group, worse_end);
    struct admin_log_head historical_pin, inside;
    uint64_t boundary;
    assert(admin_log_head(db, group, &historical_pin) == SQLITE_OK);
    assert(admin_log_position(db, group, 3, &inside, &boundary) == SQLITE_OK && inside.seq == 3 && boundary == 1);
    struct admin_log_head remote = {.seq=4};
    memcpy(remote.signature, better_end->record.signature, 64);
    struct admin_log_probe probe;
    assert(admin_log_probe_begin(db, group, &remote, &probe) == SQLITE_OK);
    const struct test_frame* remote_chain[] = {&genesis, &begin, a_wins ? &option_a : &option_b, better_end};
    unsigned queries = 0;
    while (probe.query) {
        assert(probe.query <= 4 && ++queries <= 3);
        struct admin_log_head reply = {.seq=probe.query};
        memcpy(reply.signature, remote_chain[probe.query - 1]->record.signature, 64);
        assert(admin_log_probe_reply(db, group, &probe, &reply) == SQLITE_OK);
    }
    assert(probe.same == 2 && probe.different == 3 && probe.common == 1);
    expect_fragmented_page(db, group, worse_end);
    assert(admin_log_update(db, group, 2, better + 1, 2, &projection, &changed) == SQLITE_CONSTRAINT && !changed);
    reject_at = 3;
    assert(admin_log_update(db, group, 1, better, 3, &projection, &changed) == SQLITE_AUTH && !changed);
    expect_head(db, group, worse_end);
    reject_at = 0;
    assert(admin_log_update(db, group, 1, better, 3, &projection, &changed) == SQLITE_OK && changed);
    uint8_t page[64];
    size_t size = sizeof(page);
    struct admin_log_cursor next;
    assert(admin_log_page(db, group, &historical_pin, (struct admin_log_cursor){.seq=4}, page, &size, &next) == SQLITE_BUSY);
    expect_fragmented_page(db, group, better_end);
    assert(admin_log_update(db, group, 1, worse, 3, &projection, &changed) == SQLITE_OK && !changed);
    assert(admin_log_update(db, group, 1, better, 3, &projection, &changed) == SQLITE_OK && !changed);
    make_frame(&bad, group, group_seed, better_end, ADMIN_LOG_POLICY, "{\"x\":{\"a\":1,\"a\":2}}");
    assert(admin_log_update(db, group, 4, &bad.frame, 1, &projection, &changed) == SQLITE_MISMATCH && !changed);
    expect_head(db, group, better_end);
    sql(db, "COMMIT");
    expect_head(db, group, better_end);
    assert(sqlite3_close(db) == SQLITE_OK);
    test_projection(group, group_seed, stranger, member_seed);
    test_chat_grants(group, group_seed, stranger, member_seed);
    test_initial_policy(group, group_seed, stranger, member_seed);
    test_join_episodes(group, group_seed, stranger, member_seed);
    test_replay_forks(group, group_seed, stranger, member_seed);
    if (argc == 2 && !strcmp(argv[1], "--long")) test_long_tail(group, group_seed);
    DEBUG_INFO(DEBUG_CATEGORY_GROUP, "admin log tests passed: branch order, transaction rollback and revoked authority");
    return 0;
}
