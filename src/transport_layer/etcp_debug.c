#include "etcp_debug.h"
#include "etcp.h"
#include "etcp_rs.h"
#include "../lib/debug_config.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>

IP_STR ip_to_string(uint32_t ip) {
    uint8_t* b = (uint8_t*)&ip;
    IP_STR ip_str;
    snprintf(ip_str.a, sizeof(ip_str.a), "%u.%u.%u.%u", b[3], b[2], b[1], b[0]);
    return ip_str;
}

// Строит дамп только при включённой категории; длинные цепочки секций безопасно усекаются.
void etcp_dump_pkt_sections(struct ETCP_DGRAM* pkt, struct ETCP_LINK* link, int is_send) {
    if (!pkt || !debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_DUMP)) return;

    char buf[256];
    int pos = 0;
    const char* dir = is_send ? "SEND" : "RECV";

    pos += snprintf(buf + pos, sizeof(buf) - pos, "ETCP PKT: %s ts=%u", dir, pkt->timestamp);

    uint8_t* data = pkt->data;
    uint16_t len = pkt->data_len;

    uint32_t ack_last_delivered = 0;
    int ack_count = 0;
    uint16_t ch_ret_ts = 0;
    uint16_t ch_recv_ts = 0;
    uint32_t payload_seq = 0;
    uint16_t payload_size = 0;
    int has_channel_ts = 0;
    int has_payload = 0;

    uint16_t offset = 0;
    while (offset < len && pos < (int)sizeof(buf) - 1) {
        uint8_t type = data[offset];

        switch (type) {
            case ETCP_SECTION_ACK: {
                if (offset + 2 > len) { offset = len; break; }
                ack_count = data[offset + 1];
                if (offset + ETCP_ACK_BASE_SIZE > len) { offset = len; break; }
                ack_last_delivered = (uint32_t)data[offset + 2] | ((uint32_t)data[offset + 3] << 8) |
                                     ((uint32_t)data[offset + 4] << 16) | ((uint32_t)data[offset + 5] << 24);
                uint16_t ack_rx_dup = data[offset + 6] | (data[offset + 7] << 8);
                pos += snprintf(buf + pos, sizeof(buf) - pos, " ack=%u/%d dup=%u", ack_last_delivered, ack_count, ack_rx_dup);
                unsigned section_len = etcp_ack_wire_size(data + offset);
                if (offset + section_len > len) {
                    DEBUG_WARN(DEBUG_CATEGORY_DUMP, "Short ACK section: count=%d remaining=%u required=%u",
                        ack_count, len-offset, section_len);
                    offset = len; break;
                }
                uint8_t marks = data[offset + ETCP_ACK_MARKS_AT];
                struct etcp_ack_point point;
                if (!etcp_ack_read_point(data + offset, &point)) { offset = len; break; }
                if (ack_count && pos < (int)sizeof(buf) - 1) {
                    pos += snprintf(buf + pos, sizeof(buf) - pos, "%s rx=%llu/%lluus ACKtime=%llu",
                        (marks & ETCP_ACK_COMPACT) ? " compact" : "", (unsigned long long)point.bytes,
                        (unsigned long long)point.time_us, (unsigned long long)point.created_us);
                }
                marks &= ~ETCP_ACK_COMPACT;
                if (marks && pos < (int)sizeof(buf) - 1) {
                    pos += snprintf(buf + pos, sizeof(buf) - pos, " fwd=%02x", (unsigned)marks);
                    if ((marks & ETCP_ACK_FORWARD_REPORT) && pos < (int)sizeof(buf) - 1) {
                        const uint8_t* fwd = data + offset + section_len - ETCP_ACK_FORWARD_SIZE;
                        pos += snprintf(buf + pos, sizeof(buf) - pos, "/%uus~%uus/%u:%u",
                            (fwd[0] + 256u * fwd[1]) * 100, (fwd[2] + 256u * fwd[3]) * 100, fwd[4], fwd[5]);
                    }
                }
                offset += section_len;
                break;
            }
            case ETCP_SECTION_TIMESTAMP: {
                if (offset + 5 > len) { offset = len; break; }
                ch_ret_ts = data[offset + 1] | (data[offset + 2] << 8);
                ch_recv_ts = data[offset + 3] | (data[offset + 4] << 8);
                has_channel_ts = 1;
                pos += snprintf(buf + pos, sizeof(buf) - pos, " ch_ts=%u/%u", ch_ret_ts, ch_recv_ts);
                offset += 5;
                break;
            }
            case ETCP_SECTION_PATH_CHECK:
            case ETCP_SECTION_PATH_ECHO: {
                if (offset + ETCP_PATH_SECTION_SIZE > len) { offset = len; break; }
                uint64_t id = 0;
                for (unsigned i = 0; i < 8; i++) id |= (uint64_t)data[offset+1+i] << (8*i);
                pos += snprintf(buf + pos, sizeof(buf) - pos, " %s=%llu",
                    type == ETCP_SECTION_PATH_CHECK ? "check" : "echo", (unsigned long long)id);
                offset += ETCP_PATH_SECTION_SIZE;
                break;
            }
            case ETCP_SECTION_FILLER:
                if (offset + 3 > len || offset + 3 + data[offset+1] + 256*data[offset+2] > len) { offset = len; break; }
                offset += 3 + data[offset+1] + 256*data[offset+2];
                break;
            case ETCP_SECTION_ACK_REQUEST:
                pos += snprintf(buf + pos, sizeof(buf) - pos, " till_query");
                offset++;
                break;
            case ETCP_SECTION_FORWARD_REF: {
                if (offset + ETCP_FORWARD_REF_SIZE > len) { offset = len; break; }
                uint32_t ref = 0;
                for (unsigned i = 0; i < 4; i++) ref |= (uint32_t)data[offset + 1 + i] << (8 * i);
                pos += snprintf(buf + pos, sizeof(buf) - pos, " ref=%uus/%u", ref & ((1u << ETCP_FORWARD_REF_RTT_BITS) - 1),
                    ref >> ETCP_FORWARD_REF_RTT_BITS);
                offset += ETCP_FORWARD_REF_SIZE;
                break;
            }
            case ETCP_SECTION_RS_REPORT: {
                unsigned size = etcp_rs_feedback_size(data + offset, len - offset);
                if (!size) {
                    DEBUG_WARN(DEBUG_CATEGORY_DUMP, "Invalid RS_REPORT section: remaining=%u", len - offset);
                    offset = len; break;
                }
                pos += snprintf(buf + pos, sizeof(buf) - pos, " rs_report=%u/%u", data[offset + 1], data[offset + 2]);
                offset += size;
                break;
            }
            case ETCP_SECTION_ACK_REPEAT: {
                unsigned size = etcp_ack_repeat_section_size(data + offset, len - offset);
                if (!size) {
                    DEBUG_WARN(DEBUG_CATEGORY_DUMP, "Invalid ACK_REPEAT section: remaining=%u", len - offset);
                    offset = len; break;
                }
                uint64_t first = 0;
                for (unsigned i = 0; i < 8; i++) first |= (uint64_t)data[offset + 1 + i] << (8 * i);
                unsigned span = data[offset + 9] | (unsigned)data[offset + 10] << 8;
                pos += snprintf(buf + pos, sizeof(buf) - pos, " ack_repeat=%llu/%u/%s/%uB", (unsigned long long)first, span,
                    data[offset + 11] & 0x80 ? "runs" : "bitmap", size);
                offset += size;
                break;
            }
            case ETCP_SECTION_GAP: {
                unsigned size = etcp_gap_section_size(data + offset, len - offset);
                if (!size) {
                    DEBUG_WARN(DEBUG_CATEGORY_DUMP, "Invalid GAP section: remaining=%u", len - offset);
                    offset = len; break;
                }
                uint64_t first = 0;
                for (unsigned i = 0; i < 8; i++) first |= (uint64_t)data[offset + 1 + i] << (8 * i);
                pos += snprintf(buf + pos, sizeof(buf) - pos, " gap=%llu/%uB", (unsigned long long)first, size - ETCP_GAP_HEADER_SIZE);
                offset += size;
                break;
            }
            case ETCP_SECTION_LOSS_REPORT: {
                unsigned size = etcp_loss_report_section_size(data + offset, len - offset);
                if (!size) {
                    DEBUG_WARN(DEBUG_CATEGORY_DUMP, "Invalid DATA loss report: remaining=%u", len - offset);
                    offset = len; break;
                }
                pos += snprintf(buf + pos, sizeof(buf) - pos, " loss_samples=%u", data[offset + 9]);
                offset += size;
                break;
            }
            case ETCP_SECTION_RS_BLOCK: {
                struct etcp_rs_block block;
                if (!etcp_rs_parse(data + offset, len - offset, &block)) {
                    DEBUG_WARN(DEBUG_CATEGORY_DUMP, "Invalid RS block: remaining=%u", len - offset);
                } else {
                    pos += snprintf(buf + pos, sizeof(buf) - pos, " RS=%llu/%u K=%u R=%u symbol=%u",
                        (unsigned long long)block.base, block.index, block.n - block.r, block.r, block.symbol_size);
                }
                offset = len;
                break;
            }
            case ETCP_SECTION_PAYLOAD: {
                if (offset + ETCP_PAYLOAD_HEADER_SIZE > len) { offset = len; break; }
                payload_seq = (uint32_t)data[offset + 1] | ((uint32_t)data[offset + 2] << 8) |
                              ((uint32_t)data[offset + 3] << 16) | ((uint32_t)data[offset + 4] << 24);
                payload_size = len - offset - ETCP_PAYLOAD_HEADER_SIZE;
                uint16_t attempt_no = data[offset + 5] | ((uint16_t)data[offset + 6] << 8);
                has_payload = 1;
                pos += snprintf(buf + pos, sizeof(buf) - pos, " payload=%u(seq=%u attempt=%u)",
                    payload_size, payload_seq, attempt_no);
                if (pos < (int)sizeof(buf)) {
                    uint64_t serial = 0;
                    for (unsigned i = 0; i < 8; i++) serial |= (uint64_t)data[offset + 7 + i] << (8 * i);
                    pos += snprintf(buf + pos, sizeof(buf) - pos, " link_serial=%llu", (unsigned long long)serial);
                }
                offset = len;
                break;
            }
            default:
                offset = len;
                break;
        }
    }

    if (offset < len || pos >= (int)sizeof(buf)) {
        const char marker[] = " [truncated]";
        memcpy(buf + sizeof(buf) - sizeof(marker), marker, sizeof(marker));
        DEBUG_WARN(DEBUG_CATEGORY_DUMP, "ETCP packet dump truncated: dir=%s data_len=%u offset=%u buffer=%zu",
                   dir, len, offset, sizeof(buf));
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_DUMP, "%s", buf);
}
