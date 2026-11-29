#include "admin_log.h"
#include "../transport_layer/secure_channel.h"
#include "../../lib/debug_config.h"
#include <limits.h>
#include <openssl/crypto.h>
#include <string.h>

static const uint8_t domain[] = "utun.adminlog.v2";

enum admin_log_offset {
    AL_GROUP = 16,
    AL_SEQ = 48,
    AL_TIMESTAMP = 56,
    AL_SIGNER = 64,
    AL_SUBJECT = 96,
    AL_CUT_SEQ = 128,
    AL_CUT_HASH = 136,
    AL_ACTION = 168,
    AL_PREV_SEQ = 170,
    AL_PREV_SIGNATURE = 178,
    AL_TX_START = 242,
    AL_LENGTH = 250
};

static void write_number(uint8_t* out, size_t size, uint64_t number) {
    while (size) {
        out[--size] = (uint8_t)number;
        number >>= 8;
    }
}

static uint64_t read_number(const uint8_t* in, size_t size) {
    uint64_t number = 0;
    for (size_t i = 0; i < size; i++) number = number << 8 | in[i];
    return number;
}

/* Проверить поля кодека до обращения к JSON и модели прав. */
static int record_valid(const struct admin_log_record* r) {
    const uint8_t zero[64] = {0};
    if (!r || !r->seq || r->seq > INT64_MAX || r->prev_seq != r->seq - 1 || r->timestamp > INT64_MAX ||
        !memcmp(r->group, zero, 32) || !memcmp(r->signer, zero, 32) || !r->body || !r->body_size ||
        r->body_size > ADMIN_LOG_TRANSFER_BODY_MAX || memchr(r->body, 0, r->body_size) || r->action < ADMIN_LOG_GENESIS ||
        r->action > ADMIN_LOG_TRANSFER || r->cut_seq > INT64_MAX) return 0;
    if (r->body_size > ADMIN_LOG_BODY_MAX && r->action != ADMIN_LOG_TRANSFER &&
        r->action != ADMIN_LOG_BEGIN && r->action != ADMIN_LOG_END) return 0;
    if (r->action == ADMIN_LOG_BEGIN ? r->tx_start != r->seq : r->tx_start >= r->seq) return 0;
    if (r->action == ADMIN_LOG_END && !r->tx_start) return 0;
    if ((!r->cut_seq) != (!memcmp(r->cut_hash, zero, 32))) return 0;
    if (r->seq == 1)
        return r->action == ADMIN_LOG_GENESIS && !memcmp(r->group, r->signer, 32) && !memcmp(r->prev_signature, zero, 64);
    return r->action != ADMIN_LOG_GENESIS && memcmp(r->prev_signature, zero, 64);
}

int admin_log_sign(const struct admin_log_record* r, const uint8_t seed[32], uint8_t* wire, size_t* size) {
    if (!record_valid(r) || !seed || !wire || !size || *size < ADMIN_LOG_HEADER_SIZE + r->body_size + ADMIN_LOG_SIGNATURE_SIZE) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log sign invalid record, key or capacity");
        return SQLITE_MISMATCH;
    }
    uint8_t public_key[32], transport[32], secret[32];
    int crypto = sc_identity_from_seed(seed, transport, secret, public_key);
    OPENSSL_cleanse(secret, sizeof(secret));
    if (crypto != SC_OK || memcmp(public_key, r->signer, sizeof(public_key))) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log sign key mismatch seq=%llu action=%u", (unsigned long long)r->seq, r->action);
        return SQLITE_AUTH;
    }
    memcpy(wire, domain, sizeof(domain) - 1);
    memcpy(wire + AL_GROUP, r->group, 32);
    write_number(wire + AL_SEQ, 8, r->seq);
    write_number(wire + AL_TIMESTAMP, 8, r->timestamp);
    memcpy(wire + AL_SIGNER, r->signer, 32);
    memcpy(wire + AL_SUBJECT, r->subject, 32);
    write_number(wire + AL_CUT_SEQ, 8, r->cut_seq);
    memcpy(wire + AL_CUT_HASH, r->cut_hash, 32);
    write_number(wire + AL_ACTION, 2, r->action);
    write_number(wire + AL_PREV_SEQ, 8, r->prev_seq);
    memcpy(wire + AL_PREV_SIGNATURE, r->prev_signature, 64);
    write_number(wire + AL_TX_START, 8, r->tx_start);
    write_number(wire + AL_LENGTH, 4, r->body_size);
    memcpy(wire + ADMIN_LOG_HEADER_SIZE, r->body, r->body_size);
    size_t body_end = ADMIN_LOG_HEADER_SIZE + r->body_size;
    if (sc_ed25519_sign(seed, wire, body_end, wire + body_end) != SC_OK) {
        DEBUG_ERROR(DEBUG_CATEGORY_GROUP, "admin log signature generation failed seq=%llu action=%u", (unsigned long long)r->seq, r->action);
        return SQLITE_ERROR;
    }
    *size = body_end + ADMIN_LOG_SIGNATURE_SIZE;
    return SQLITE_OK;
}

int admin_log_decode(const struct admin_log_frame* frame, const uint8_t group[32], struct admin_log_record* out) {
    if (!frame || !frame->data || !group || !out || frame->size <= ADMIN_LOG_HEADER_SIZE + ADMIN_LOG_SIGNATURE_SIZE ||
        frame->size > ADMIN_LOG_FRAME_MAX || memcmp(frame->data, domain, sizeof(domain) - 1)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log decode invalid version or frame size=%zu", frame ? frame->size : 0);
        return SQLITE_MISMATCH;
    }
    const uint8_t* wire = frame->data;
    size_t bytes = frame->size - ADMIN_LOG_HEADER_SIZE - ADMIN_LOG_SIGNATURE_SIZE;
    if (bytes != read_number(wire + AL_LENGTH, 4) || memcmp(wire + AL_GROUP, group, 32)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log decode group or payload mismatch seq=%llu",
                   (unsigned long long)read_number(wire + AL_SEQ, 8));
        return SQLITE_MISMATCH;
    }
    struct admin_log_record r = {
        .seq = read_number(wire + AL_SEQ, 8), .timestamp = read_number(wire + AL_TIMESTAMP, 8),
        .prev_seq = read_number(wire + AL_PREV_SEQ, 8), .cut_seq = read_number(wire + AL_CUT_SEQ, 8),
        .tx_start = read_number(wire + AL_TX_START, 8),
        .action = (uint16_t)read_number(wire + AL_ACTION, 2), .body = wire + ADMIN_LOG_HEADER_SIZE, .body_size = bytes
    };
    memcpy(r.group, wire + AL_GROUP, 32);
    memcpy(r.signer, wire + AL_SIGNER, 32);
    memcpy(r.subject, wire + AL_SUBJECT, 32);
    memcpy(r.cut_hash, wire + AL_CUT_HASH, 32);
    memcpy(r.prev_signature, wire + AL_PREV_SIGNATURE, 64);
    memcpy(r.signature, r.body + bytes, 64);
    if (!record_valid(&r)) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log decode malformed fields seq=%llu action=%u", (unsigned long long)r.seq, r.action);
        return SQLITE_MISMATCH;
    }
    int rc = sc_ed25519_verify(r.signer, wire, ADMIN_LOG_HEADER_SIZE + bytes, r.signature);
    if (rc != SC_OK) {
        DEBUG_WARN(DEBUG_CATEGORY_GROUP, "admin log signature rejected seq=%llu action=%u signer=%s crypto=%d",
                   (unsigned long long)r.seq, r.action, sc_public_key_hex(r.signer, (char[65]){0}), rc);
        return rc == SC_ERR_AUTH_FAILED ? SQLITE_AUTH : SQLITE_ERROR;
    }
    *out = r;
    return SQLITE_OK;
}

int admin_log_preference(const struct admin_log_record* first, const struct admin_log_record* second) {
    int first_group = !memcmp(first->signer, first->group, 32);
    int second_group = !memcmp(second->signer, second->group, 32);
    if (first_group != second_group) return first_group - second_group;
    int order = memcmp(first->signature, second->signature, ADMIN_LOG_SIGNATURE_SIZE);
    return (order < 0) - (order > 0);
}
