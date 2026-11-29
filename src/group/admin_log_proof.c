#include "admin_log.h"
#include "member_log.h"
#include "../transport_layer/secure_channel.h"
#include "../../lib/debug_config.h"
#include <string.h>

static int proof_record(const struct admin_log_frame* frame, const uint8_t group[32],
    const uint8_t subject[32], struct member_log_record* record) {
    return frame && !member_log_decode(frame->data, frame->size, subject, record) && !memcmp(record->group_ed, group, 32);
}

static int follows(const struct member_log_record* child, const struct member_log_record* parent) {
    return child->seq == parent->seq + 1 && !memcmp(child->previous, parent->hash, 32);
}

int admin_log_verify_member_proof(const uint8_t group[32], const uint8_t subject[32], enum admin_log_proof_kind kind,
    const struct admin_log_frame* parent, const struct admin_log_frame* first, const struct admin_log_frame* second,
    uint64_t* invalid_from) {
    if (!group || !subject || !invalid_from || (kind != ADMIN_LOG_PROOF_FORK && kind != ADMIN_LOG_PROOF_TIME)) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log proof invalid arguments kind=%d", kind);
        return SQLITE_MISUSE;
    }
    struct member_log_record a, b, base = {0};
    const char* stage = "signature or group";
    if (!proof_record(first, group, subject, &a) || !proof_record(second, group, subject, &b)) goto invalid;
    if (kind == ADMIN_LOG_PROOF_TIME) {
        stage = "timestamp or parent";
        if (parent || !follows(&b, &a) || b.time_us > a.time_us) goto invalid;
    } else {
        if (parent && !proof_record(parent, group, subject, &base)) goto invalid;
        stage = "different children of the same parent";
        if (!follows(&a, &base) || !follows(&b, &base) || !memcmp(a.hash, b.hash, 32)) goto invalid;
    }
    *invalid_from = b.seq;
    DEBUG_DEBUG(DEBUG_CATEGORY_GROUP, "admin log member proof verified group=%s subject=%s kind=%d seq=%llu",
        sc_public_key_hex(group, (char[65]){0}), sc_public_key_hex(subject, (char[65]){0}), kind, (unsigned long long)b.seq);
    return SQLITE_OK;
invalid:
    DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log member proof rejected group=%s subject=%s kind=%d stage=%s",
        sc_public_key_hex(group, (char[65]){0}), sc_public_key_hex(subject, (char[65]){0}), kind, stage);
    return SQLITE_AUTH;
}
