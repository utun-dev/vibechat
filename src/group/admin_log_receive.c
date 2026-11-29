#include "admin_log_receive.h"
#include "admin_state.h"
#include "../../lib/debug_config.h"
#include "../../lib/mem.h"
#include <limits.h>
#include <string.h>

#define RECEIVE_BYTES_MAX (128u * 1024u * 1024u)

struct admin_log_receive {
    uint8_t group[32];
    struct admin_log_head base, tip;
    struct admin_log_cursor next;
    struct admin_log_frame* frames;
    size_t count, capacity, bytes;
    int failed;
};

static uint64_t number(const uint8_t* data, size_t size) {
    uint64_t value = 0;
    for (size_t i = 0; i < size; i++) value = value << 8 | data[i];
    return value;
}

static int valid_head(const struct admin_log_head* head) {
    const uint8_t zero[64] = {0};
    return head && head->seq <= INT64_MAX && ((!head->seq) == (!memcmp(head->signature, zero, 64)));
}

int admin_log_receive_begin(const uint8_t group[32], const struct admin_log_head* base, const struct admin_log_head* tip,
    struct admin_log_receive** out) {
    if (!group || !out || !valid_head(base) || !valid_head(tip) || base->seq > tip->seq ||
        (base->seq == tip->seq && memcmp(base->signature, tip->signature, 64))) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log receive invalid bounds");
        return SQLITE_MISMATCH;
    }
    struct admin_log_receive* result = u_calloc(1, sizeof(*result));
    if (!result) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log receive allocation failed");
        return SQLITE_NOMEM;
    }
    memcpy(result->group, group, 32);
    result->base = *base;
    result->tip = *tip;
    result->next.seq = base->seq + 1;
    *out = result;
    return SQLITE_OK;
}

static int add_frame(struct admin_log_receive* receive, size_t bytes) {
    if (bytes > RECEIVE_BYTES_MAX - receive->bytes) return SQLITE_TOOBIG;
    if (receive->count == receive->capacity) {
        size_t capacity = receive->capacity ? receive->capacity * 2 : 16;
        struct admin_log_frame* frames = u_realloc(receive->frames, capacity * sizeof(*frames));
        if (!frames) return SQLITE_NOMEM;
        receive->frames = frames;
        receive->capacity = capacity;
    }
    uint8_t* data = u_malloc(bytes);
    if (!data) return SQLITE_NOMEM;
    receive->frames[receive->count++] = (struct admin_log_frame){data, bytes};
    receive->bytes += bytes;
    return SQLITE_OK;
}

/* Собрать один фрагмент без пропусков и изменения размера уже начатой записи. */
static int receive_fragment(struct admin_log_receive* receive, const uint8_t* page, size_t size, size_t* consumed) {
    const size_t header = 18;
    if (size <= header || receive->next.seq > receive->tip.seq) return SQLITE_MISMATCH;
    uint64_t seq = number(page, 8);
    size_t offset = (size_t)number(page + 8, 4);
    size_t total = (size_t)number(page + 12, 4);
    size_t fragment = (size_t)number(page + 16, 2);
    if (seq != receive->next.seq || offset != receive->next.offset ||
        total <= ADMIN_LOG_HEADER_SIZE + ADMIN_LOG_SIGNATURE_SIZE || total > ADMIN_LOG_FRAME_MAX ||
        offset >= total || !fragment || fragment > total - offset || fragment > size - header)
        return SQLITE_MISMATCH;
    if (!offset) {
        int rc = add_frame(receive, total);
        if (rc) return rc;
    }
    struct admin_log_frame* frame = &receive->frames[receive->count - 1];
    if (frame->size != total) return SQLITE_MISMATCH;
    memcpy((uint8_t*)frame->data + offset, page + header, fragment);
    offset += fragment;
    receive->next.offset = offset == total ? 0 : (uint32_t)offset;
    if (offset == total) receive->next.seq++;
    *consumed = header + fragment;
    return SQLITE_OK;
}

int admin_log_receive_page(struct admin_log_receive* receive, const uint8_t* page, size_t size, struct admin_log_cursor* next) {
    if (!receive || receive->failed || !page || !size || !next) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log receive invalid page arguments");
        return SQLITE_MISUSE;
    }
    size_t offset = 0;
    while (offset < size) {
        size_t consumed;
        int rc = receive_fragment(receive, page + offset, size - offset, &consumed);
        if (rc) {
            receive->failed = 1;
            DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log receive rejected seq=%llu offset=%u page_bytes=%zu rc=%d",
                (unsigned long long)receive->next.seq, receive->next.offset, size, rc);
            return rc;
        }
        offset += consumed;
    }
    *next = receive->next;
    return SQLITE_OK;
}

int admin_log_receive_commit(sqlite3* db, struct admin_log_receive* receive, int* changed) {
    if (changed) *changed = 0;
    if (!db || sqlite3_get_autocommit(db) || !receive || receive->failed || !changed ||
        receive->next.seq != receive->tip.seq + 1 || receive->next.offset) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log receive requires complete tail and WRITE");
        return SQLITE_MISUSE;
    }
    struct admin_log_head actual;
    uint64_t boundary;
    int rc = admin_log_position(db, receive->group, receive->base.seq, &actual, &boundary);
    if (rc == SQLITE_NOTFOUND || (!rc && (boundary != actual.seq || memcmp(actual.signature, receive->base.signature, 64)))) {
        DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin log receive local base changed seq=%llu", (unsigned long long)receive->base.seq);
        return SQLITE_BUSY;
    }
    if (rc || !receive->count) return rc;
    const struct admin_log_frame* final = &receive->frames[receive->count - 1];
    if (memcmp(final->data + final->size - ADMIN_LOG_SIGNATURE_SIZE, receive->tip.signature, ADMIN_LOG_SIGNATURE_SIZE)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log receive final signature differs from announced head seq=%llu",
            (unsigned long long)receive->tip.seq);
        return SQLITE_MISMATCH;
    }
    return admin_state_update(db, receive->group, receive->base.seq, receive->frames, receive->count, changed);
}

int admin_log_receive_join(sqlite3* db, struct admin_log_receive* receive, const uint8_t inviter[32], const uint8_t guest[32],
    uint64_t attempt, const struct admin_log_head* expected, int* changed) {
    if (changed) *changed = 0;
    if (!db || sqlite3_get_autocommit(db) || !receive || !inviter || !guest || !attempt || !valid_head(expected) ||
        !expected->seq || expected->seq > receive->tip.seq || !changed) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN receive invalid bounds or caller transaction");
        return SQLITE_MISUSE;
    }

    int rc = sqlite3_exec(db, "SAVEPOINT admin_log_join", NULL, NULL, NULL);
    if (rc) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin JOIN receive savepoint failed rc=%d", rc);
        return rc;
    }
    int applied;
    struct admin_log_head position;
    uint64_t boundary;
    rc = admin_log_receive_commit(db, receive, &applied);
    if (!rc) rc = admin_log_position(db, receive->group, receive->tip.seq, &position, &boundary);
    if (rc == SQLITE_NOTFOUND || (!rc && (boundary != receive->tip.seq || memcmp(position.signature, receive->tip.signature, 64))))
        rc = SQLITE_BUSY;
    if (!rc) rc = admin_state_join_read(db, receive->group, inviter, guest, attempt, &position);
    if (!rc && (position.seq != expected->seq || memcmp(position.signature, expected->signature, 64))) rc = SQLITE_AUTH;
    if (!rc) rc = sqlite3_exec(db, "RELEASE admin_log_join", NULL, NULL, NULL);
    if (!rc) {
        *changed = applied;
        DEBUG_INFO(DEBUG_CATEGORY_GROUP, "admin JOIN receive confirmed attempt=%016llx seq=%llu head=%llu changed=%d",
            (unsigned long long)attempt, (unsigned long long)expected->seq, (unsigned long long)receive->tip.seq, applied);
        return SQLITE_OK;
    }
    int rollback = sqlite3_exec(db, "ROLLBACK TO admin_log_join; RELEASE admin_log_join", NULL, NULL, NULL);
    if (rollback) DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin JOIN receive rollback failed rc=%d", rollback);
    DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin JOIN receive rejected attempt=%016llx seq=%llu head=%llu rc=%d",
        (unsigned long long)attempt, (unsigned long long)expected->seq, (unsigned long long)receive->tip.seq, rc);
    return rc;
}

void admin_log_receive_free(struct admin_log_receive* receive) {
    if (!receive) return;
    for (size_t i = 0; i < receive->count; i++) u_free((void*)receive->frames[i].data);
    u_free(receive->frames);
    u_free(receive);
}
