#include "etcp.h"
#include "etcp_bbr.h"
#include "etcp_adaptive.h"
#include "etcp_link_io.h"
#include "etcp_loadbalancer.h"
#include "etcp_rs.h"
#include "../utun_instance.h"
#include "../lib/debug_config.h"
#include "../lib/mem.h"
#include "../lib/strbuf.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void retransmit_cb(void* arg);
#define JITTER_JUMP_US 7000u   // Минимальный разрыв уровней относительной задержки.
#define LOSS_MARGIN_US 4000u   // Запас при учёте потерь и проверке, что GAP успеет до RTO.
#define GAP_MARGIN_US 1000u    // Один шаг гистограммы задержки сверх измеренного обгона до отправки GAP.
#define REORDER_MAX_US 100000u // Предел поправки при широком разбросе или неизвестном порядке.
#define DATA_TIMING_MAX_GAP_US 2000000u  // Короче периода 16-битной метки отправки (6,5536 с).

int etcp_forward_udp(const struct ETCP_LINK* link) {
    return link->conn && !link->is_tcp && !link->conn->is_tcp;
}

void etcp_tx_set_stream_queue(struct ETCP_CONN* conn, uint64_t bytes) {
    if (!conn) { DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "STREAM queue update missing connection"); return; }
    if (!conn->rs_stream_limits.max_k) bytes = 0;
    if (bytes == conn->stream_queued_bytes) return;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] STREAM pending before ETCP bytes=%llu->%llu", conn->log_name,
        (unsigned long long)conn->stream_queued_bytes, (unsigned long long)bytes);
    conn->stream_queued_bytes = bytes;
}

void etcp_forward_ref(struct ETCP_LINK* link, uint32_t reference, uint64_t now_us) {
    uint32_t rtt_us = reference & ((1u << ETCP_FORWARD_REF_RTT_BITS) - 1);
    unsigned generation = reference >> ETCP_FORWARD_REF_RTT_BITS;
    if (!etcp_forward_udp(link) || rtt_us < BBR_FORWARD_REF_MIN_US || rtt_us > BBR_FORWARD_REF_MAX_US) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid UDP forward reference path=%u rtt_us=%u", link->etcp->log_name, link->local_link_id, rtt_us);
        return;
    }
    struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    unsigned change = (generation - rx->ref_generation) & 2047;
    if (rx->ref_us && change >= 1024) return; // Переставленный старый пакет.
    if (!rx->ref_us || change) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] UDP forward reference path=%u rtt_us=%u->%u generation=%u",
            link->etcp->log_name, link->local_link_id, rx->ref_us, rtt_us, generation);
        if (change) *rx = (struct ETCP_FORWARD_RX){0};
        rx->ref_generation = (uint16_t)generation;
    }
    rx->ref_us = rtt_us; rx->ref_at_us = now_us;
}

unsigned etcp_forward_marks(const struct ETCP_LINK* link, uint64_t now_us) {
    const struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    if (!rx->ref_us || now_us < rx->ref_at_us || now_us - rx->ref_at_us > 3000000) return 0;
    if (!rx->flags_us || now_us < rx->flags_us || now_us - rx->flags_us > 2u * bbr_forward_period_us(rx->ref_us))
        return rx->flags & (BBR_FWD_QUEUE | BBR_FWD_LOSS);
    return rx->flags;
}

/* Без свежих ранних меток RX возвращаем штатные пороги даже при продолжающемся потоке DATA. */
static int data_history_fresh(const struct ETCP_DATA_HISTORY* h, uint64_t serial, uint64_t now_us) {
    return h && h->head >> 32 == serial >> 32 && now_us >= h->profile_us && now_us - h->profile_us < 1000000;
}

/* Частота перестановок не показывает их длительность. Оцениваем разброс по соседним DATA в порядке отправки. */
int etcp_rx_low_jitter(const struct ETCP_LINK* link, uint64_t now_us) {
    const struct ETCP_DATA_HISTORY* h = link->data_history;
    return data_history_fresh(h, (uint64_t)link->rx_order.stream << 32, now_us) &&
        h->profile_samples >= 64 && h->shape == ETCP_JITTER_LOW;
}

// Для учёта потерь и запроса GAP берём одну оценку длительности обгона, без запаса.
static uint32_t data_reorder_us(const struct ETCP_DATA_HISTORY* h, int frequent) {
    uint32_t lag = h->lag_us > h->last_lag_us ? h->lag_us : h->last_lag_us;
    if (frequent && h->reorder_us > lag) lag = h->reorder_us;
    return lag;
}

static uint32_t data_history_noise(const struct ETCP_LINK* link, uint64_t serial, uint64_t now_us) {
    const struct ETCP_DATA_HISTORY* h = link->data_history;
    if (!data_history_fresh(h, serial, now_us)) return 0;
    if (h->noise_us) return h->noise_us;
    /* Переход на шумный путь виден по обгонам ещё до смены центральных квантилей. */
    uint32_t lag = h->lag_us > h->reorder_us ? h->lag_us : h->reorder_us;
    if (link->rx_order.reordered >= ETCP_LINK_REORDER_LIMIT && lag >= JITTER_JUMP_US) return lag < 50000 ? lag : 50000;
    return 0;
}

/* Нижний край окна гасит единичные пики. Учим шум только возле базовой задержки. */
static void forward_delay_window(struct ETCP_LINK* link, uint64_t now_us) {
    struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    if (!rx->samples) { rx->delay_high = rx->delay_low = 0; return; }
    uint64_t age = now_us - rx->epoch_us;
    int64_t drift = (int64_t)(age / 1000 * ETCP_ACK_CLOCK_DRIFT_PPM / 1000);
    int64_t excess = rx->window_min_us - rx->base_us;
    uint32_t filtered = excess <= 0 ? 0 : excess > UINT32_MAX ? UINT32_MAX : (uint32_t)excess;
    rx->multiple_data = rx->samples >= 2;
    uint32_t scale = bbr_forward_queue_scale_us(rx->ref_us, rx->multiple_data);
    uint32_t warn = scale / 10;
    if (rx->flags_us && filtered <= warn && rx->prior_min_us <= warn && !(rx->flags & BBR_FWD_QUEUE)) {
        uint32_t before = (uint32_t)rx->prior_min_us;
        uint32_t noise = before > filtered ? before - filtered : filtered - before;
        rx->jitter_us = (7 * rx->jitter_us + noise + 7) / 8;
    }
    rx->prior_min_us = filtered; rx->delay_us = filtered;
    struct bbr_forward_thresholds limits = bbr_forward_thresholds(rx->ref_us, scale, rx->jitter_us);
    uint32_t clear = limits.clear_us;
    uint32_t threshold = warn + 2 * rx->jitter_us;
    /* При частых обгонах до минимума доходят лишь несколько DATA. На короткой
     * выборке учитываем четверть наблюдаемого разброса даже при тихой старой базе. */
    uint32_t noise = data_history_noise(link, rx->serial, now_us);
    if (noise && rx->samples < 8 && threshold < noise / 4) threshold = noise / 4;
    rx->threshold_us = threshold; rx->clear_us = clear; rx->drift_us = drift;
    unsigned prev = rx->flags;
    rx->flags = (rx->flags | BBR_FWD_VALID) & ~(BBR_FWD_NOISY | BBR_FWD_DRAINED);
    if (rx->jitter_us > limits.jitter_limit_us || drift > (int64_t)clear) rx->flags |= BBR_FWD_NOISY;
    if ((int64_t)filtered - drift >= threshold) {
        if (rx->delay_high < BBR_FORWARD_DELAY_WINDOWS) rx->delay_high++;
        if (rx->delay_high >= BBR_FORWARD_DELAY_WINDOWS) rx->flags |= BBR_FWD_QUEUE;
    } else rx->delay_high = 0;
    if ((uint64_t)filtered + (uint64_t)drift <= clear) {
        if (rx->delay_low < BBR_FORWARD_DELAY_WINDOWS) rx->delay_low++;
        if (rx->delay_low >= BBR_FORWARD_DELAY_WINDOWS) {
            rx->flags = (rx->flags & ~BBR_FWD_QUEUE) | BBR_FWD_DRAINED;
            /* Продлевать чистую опору, не объявляя накопившуюся очередь базой. */
            int64_t allowed = rx->base_us + drift;
            rx->base_us = rx->window_min_us < allowed ? rx->window_min_us : allowed;
            rx->epoch_us = now_us;
        }
    } else rx->delay_low = 0;
    rx->flags_us = now_us;
    rx->last_period_us = bbr_forward_period_us(rx->ref_us);
    rx->last_window_us = (uint32_t)(now_us - rx->window_start_us);
    rx->last_samples = rx->samples; rx->last_extended = rx->extending;
    rx->extending = 0;
    if ((prev ^ rx->flags) & BBR_FWD_QUEUE)
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RX path=%u marks=%s extra_us=%u threshold_us=%u clear_us=%u drift_us=%lld",
            link->etcp->log_name, link->local_link_id, bbr_diag_marks(rx->flags).text, filtered, threshold, clear, (long long)drift);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] forward delay path=%u flags=%s->%s extra_us=%u jitter_us=%u threshold_us=%u clear_us=%u "
            "samples=%u jitter_limit_us=%u drift_us=%lld window_us=%llu rel_tt_noise_us=%u",
            link->etcp->log_name, link->local_link_id, bbr_diag_marks(prev).text, bbr_diag_marks(rx->flags).text,
            filtered, rx->jitter_us, threshold, clear, rx->samples, limits.jitter_limit_us, (long long)drift,
            (unsigned long long)(now_us - rx->window_start_us), data_history_noise(link, rx->serial, now_us));
}

void etcp_forward_data(struct ETCP_LINK* link, uint64_t serial, uint16_t stamp, uint64_t received_us) {
    struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    if (!etcp_forward_udp(link) || !rx->ref_us || !received_us || serial <= rx->serial ||
        (uint8_t)(serial >> 32) != link->remote_link_id || serial >> 32 < link->rx_order.stream) return;
    /* Обработка DATA и чтение сокета могут идти в разном порядке. Старая отметка текущего
     * потока не доказывает простой и не должна превращать занятую очередь в новую опору. */
    if (serial >> 32 == rx->serial >> 32 && received_us < rx->arrival_us) {
        uint32_t count = ++rx->time_reorders;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] forward path=%u older RX time ignored serial=%llu back_us=%llu count=%u flags=%s extra_us=%u",
                link->etcp->log_name, link->local_link_id, (unsigned long long)serial,
                (unsigned long long)(rx->arrival_us - received_us), count, bbr_diag_marks(rx->flags).text, rx->delay_us);
        return;
    }
    uint64_t elapsed = received_us >= rx->arrival_us ? received_us - rx->arrival_us : 0;
    uint32_t send_us = (uint16_t)(stamp - rx->stamp) * 100u;
    if (!rx->serial || serial >> 32 != rx->serial >> 32 || elapsed > DATA_TIMING_MAX_GAP_US || send_us > DATA_TIMING_MAX_GAP_US) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] forward path=%u new timing epoch serial=%llu rx_gap_us=%llu tx_gap_us=%u",
            link->etcp->log_name, link->local_link_id, (unsigned long long)serial, (unsigned long long)elapsed, send_us);
        rx->epoch_us = rx->window_start_us = rx->last_gap_us = received_us;
        rx->last_samples = rx->extending = rx->last_extended = 0;
        rx->tx_gap_us = rx->jitter_us = rx->delay_us = rx->multiple_data = 0;
        rx->flags_us = 0;
        if (serial >> 32 != rx->serial >> 32) rx->loss_next = rx->loss_count = rx->missing = rx->missing_p95 = 0;
        rx->offset_us = rx->base_us = rx->prior_min_us = 0;
        rx->samples = rx->delay_high = rx->delay_low = rx->loss_high = rx->flags = 0;
    } else {
        uint32_t period = bbr_forward_period_us(rx->ref_us);
        /* На медленном пути между DATA проходит больше RTT. Два сопоставимых плановых
         * интервала соседних TX позволяют закрывать окна даже при пустом flight. */
        int adjacent = serial == rx->serial + 1;
        uint32_t prev = rx->tx_gap_us;
        rx->tx_gap_us = adjacent ? send_us : 0;
        int regular = adjacent && prev && send_us >= prev * 3 / 4 && send_us <= prev * 5 / 4;
        if ((!regular && elapsed > 2u * period) ||
            elapsed > (uint64_t)send_us + (rx->ref_us / 10 > 5000 ? rx->ref_us / 10 : 5000)) rx->last_gap_us = received_us;
        rx->offset_us += (int64_t)elapsed - send_us;
        if (rx->offset_us < rx->base_us) { rx->base_us = rx->offset_us; rx->epoch_us = received_us; }
        if (!regular && elapsed > rx->ref_us + period && send_us > rx->ref_us + period) {
            /* Не считать замер до паузы свежим и не склеивать окна по обе стороны паузы. */
            rx->window_start_us = received_us; rx->samples = rx->delay_high = rx->delay_low = 0;
            rx->extending = 0;
        } else if (received_us - rx->window_start_us >= period) {
            /* При частых скачках один-два DATA редко попадают на нижний край relTT. Даём минимуму
             * ещё до одного периода. Явная очередь и плотное окно не требуют досбора. */
            uint32_t noise = data_history_noise(link, serial, received_us);
            uint32_t extra = period < 20000 ? period : 20000;
            if (!noise || rx->samples >= 8 || rx->window_min_us - rx->base_us > noise || received_us - rx->window_start_us >= period + extra) {
                forward_delay_window(link, received_us);
                rx->window_start_us = received_us; rx->samples = 0;
            } else if (!rx->extending) {
                rx->extending = 1;
                DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP forward collecting minimum path=%u samples=%u period_us=%u extra_us=%u noise_us=%u",
                    link->etcp->log_name, link->local_link_id, rx->samples, period, extra, noise);
            }
        }
    }
    rx->serial = serial; rx->stamp = stamp; rx->arrival_us = received_us;
    if (!rx->samples || rx->offset_us < rx->window_min_us) rx->window_min_us = rx->offset_us;
    if (rx->samples < UINT16_MAX) rx->samples++;
}

/* Пропуски сравниваются с p95 обычных окон; поздние DATA уже исключены вызывающим. */
static void forward_loss_window(struct ETCP_LINK* link, uint64_t start_us, unsigned missing, unsigned late) {
    struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    if (!rx->ref_us || !start_us || rx->ref_at_us + 3000000 < rx->arrival_us || rx->last_gap_us >= start_us || late) {
        rx->loss_high = 0;
        if (!rx->serial || rx->last_gap_us >= start_us) rx->flags &= ~BBR_FWD_LOSS;
        return;
    }
    unsigned histogram[ETCP_LOSS_WINDOW_PACKETS + 1] = {0}, missing_p95 = 0, sum = 0;
    for (unsigned i = 0; i < rx->loss_count; i++) histogram[rx->baseline_loss[i]]++;
    while (missing_p95 < ETCP_LOSS_WINDOW_PACKETS && (sum += histogram[missing_p95]) * 100 < rx->loss_count * 95) missing_p95++;
    rx->missing = (uint8_t)missing; rx->missing_p95 = (uint8_t)missing_p95;
    unsigned threshold = missing_p95 + 2 > 3 ? missing_p95 + 2 : 3;
    if (rx->loss_count >= 8 && missing >= threshold) {
        if (rx->loss_high < 2 && ++rx->loss_high == 2) {
            rx->flags |= BBR_FWD_LOSS;
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] forward losses path=%u missing=%u missing_p95=%u threshold=%u",
                link->etcp->log_name, link->local_link_id, missing, missing_p95, threshold);
        }
        return;
    }
    rx->loss_high = 0; rx->flags &= ~BBR_FWD_LOSS;
    if (!(rx->flags & (BBR_FWD_QUEUE | BBR_FWD_NOISY))) {
        rx->baseline_loss[rx->loss_next++ % sizeof(rx->baseline_loss)] = (uint8_t)missing;
        if (rx->loss_count < sizeof(rx->baseline_loss)) rx->loss_count++;
    }
}

int etcp_ack_timing_trend(const struct ETCP_ACK_TIMING* previous, const struct ETCP_ACK_TIMING* current,
    uint32_t max_interval_us, uint32_t drift_ppm, struct ETCP_ACK_TREND* trend) {
    if (!trend) { DEBUG_WARN(DEBUG_CATEGORY_ETCP, "ACK trend: missing output"); return 0; }
    memset(trend, 0, sizeof(*trend));
    if (!previous || !current || !max_interval_us || drift_ppm > 1000000) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "ACK trend: invalid arguments previous=%p current=%p horizon_us=%u drift_ppm=%u",
            (const void*)previous, (const void*)current, max_interval_us, drift_ppm);
        return 0;
    }
    if (!previous->attempt_id || !current->attempt_id || previous->attempt_id == current->attempt_id ||
        current->local_send_us <= previous->local_send_us || current->local_ack_us <= previous->local_ack_us ||
        current->peer_receive_us < previous->peer_receive_us || current->peer_ack_us < previous->peer_ack_us) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "ACK trend skipped: missing/repeated/unordered attempts=%llu/%llu local=%llu/%llu peer=%llu/%llu",
            (unsigned long long)previous->attempt_id, (unsigned long long)current->attempt_id,
            (unsigned long long)previous->local_send_us, (unsigned long long)current->local_send_us,
            (unsigned long long)previous->peer_receive_us, (unsigned long long)current->peer_receive_us);
        return 0;
    }
    uint64_t sent = current->local_send_us - previous->local_send_us;
    uint64_t received = current->peer_receive_us - previous->peer_receive_us;
    uint64_t created = current->peer_ack_us - previous->peer_ack_us;
    uint64_t processed = current->local_ack_us - previous->local_ack_us;
    uint64_t interval = sent > received ? sent : received;
    if (created > interval) interval = created;
    if (processed > interval) interval = processed;
    if (interval > max_interval_us) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "ACK trend skipped: interval_us=%llu horizon_us=%u",
            (unsigned long long)interval, max_interval_us);
        return 0;
    }
    uint64_t error = (interval * drift_ppm + 999999) / 1000000 + 2;
    trend->interval_us = interval; trend->clock_error_us = error > UINT32_MAX ? UINT32_MAX : error;
    trend->forward_delta_us = (int64_t)received - (int64_t)sent;
    trend->backward_delta_us = (int64_t)processed - (int64_t)created;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "ACK trend attempts=%llu/%llu interval_us=%u forward_delta_us=%lld backward_delta_us=%lld "
        "clock_error_us=%u drift_ppm=%u", (unsigned long long)previous->attempt_id, (unsigned long long)current->attempt_id,
        trend->interval_us, (long long)trend->forward_delta_us, (long long)trend->backward_delta_us, trend->clock_error_us, drift_ppm);
    return 1;
}

static struct INFLIGHT_PACKET* logical_find(struct ETCP_CONN* conn, uint32_t seq) {
    struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)queue_find_data_by_index(conn->input_wait_ack, &seq);
    if (!packet) packet = (struct INFLIGHT_PACKET*)queue_find_data_by_index(conn->input_send_q, &seq);
    return packet;
}

static unsigned bitmap_test(const uint8_t* bits, unsigned pos) {
    return (bits[pos / 8] >> (pos % 8)) & 1u;
}

static void bitmap_set(uint8_t* bits, unsigned pos) {
    bits[pos / 8] |= 1u << (pos % 8);
}

static void bitmap_clear(uint8_t* bits, unsigned pos) {
    bits[pos / 8] &= ~(1u << (pos % 8));
}

#define REPEAT_HISTORY 1024u
#define REPEAT_INDEX_MAX 16384u
#define REPEAT_WORDS (ETCP_ACK_REPEAT_SPAN / 64)
#define REPEAT_BODY (ETCP_ACK_REPEAT_SPAN / 8)
#define REPEAT_RLE 0x80
#define REPEAT_INTERVAL_US 2000

struct ETCP_ACK_REPEAT_RX {
    uint64_t low, high;        // Границы номеров текущего поколения, включая вытесненные снизу.
    uint64_t next, end;        // Курсор и фиксированный конец прохода.
    uint64_t last_emit_us;     // Время принятия последней секции транспортом.
    struct { uint64_t serial, ordinal; } slot[REPEAT_HISTORY]; // Полный тег и носитель последнего ACK.
};

struct ETCP_ACK_REPEAT_TX {
    unsigned size;
    uint64_t occupied[REPEAT_INDEX_MAX / 64];
    struct ETCP_TX_ATTEMPT* slot[];
};

static uint64_t repeat_read(const uint8_t* data, unsigned bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; i++) value |= (uint64_t)data[i] << (8 * i);
    return value;
}

static void repeat_write(uint8_t* data, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; i++) data[i] = value >> (8 * i);
}

static uint64_t repeat_low_bits(unsigned bits) {
    return bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}

/* Найти первый бит, отличный от value, либо конец. Сканирование целыми словами. */
static unsigned repeat_run_end(const uint64_t* mask, unsigned pos, unsigned end, int value) {
    while (pos < end) {
        uint64_t different = (value ? ~mask[pos / 64] : mask[pos / 64]) >> (pos % 64);
        if (different) {
            unsigned next = pos + (unsigned)__builtin_ctzll(different);
            return next < end ? next : end;
        }
        pos = (pos / 64 + 1) * 64;
    }
    return end;
}

static unsigned repeat_decode(const uint8_t* data, unsigned len, uint64_t* mask) {
    if (len <= ETCP_ACK_REPEAT_HEADER_SIZE || data[0] != ETCP_SECTION_ACK_REPEAT) return 0;
    uint64_t first = repeat_read(data + 1, 8);
    unsigned span = repeat_read(data + 9, 2), bytes = data[11] & 0x7f;
    if (!(first >> 40) || !(uint8_t)(first >> 32) || !(uint32_t)first || !span || span > ETCP_ACK_REPEAT_SPAN ||
        span - 1 > UINT32_MAX - (uint32_t)first || !bytes || bytes > REPEAT_BODY || len - ETCP_ACK_REPEAT_HEADER_SIZE < bytes) return 0;
    const uint8_t* body = data + ETCP_ACK_REPEAT_HEADER_SIZE;
    memset(mask, 0, REPEAT_WORDS * sizeof(*mask));
    if (data[11] & REPEAT_RLE) {
        unsigned pos = 0, value = 1;
        for (unsigned i = 0; i < bytes; value ^= 1) {
            unsigned run = body[i++];
            if (!run) {
                if (bytes - i < 2) return 0;
                run = repeat_read(body + i, 2); i += 2;
                if (run < 256) return 0;
            }
            if (run > span - pos) return 0;
            unsigned end = pos + run;
            if (!value) pos = end;
            while (pos < end) {
                unsigned width = 64 - pos % 64;
                if (width > end - pos) width = end - pos;
                mask[pos / 64] |= repeat_low_bits(width) << (pos % 64); pos += width;
            }
        }
        if (pos != span || value) return 0; // Ряд должен закончиться подтверждённым run.
    } else {
        if (bytes != (span + 7) / 8 || ((span % 8) && (body[bytes - 1] >> (span % 8)))) return 0;
        if (!(body[0] & 1) || !(body[(span - 1) / 8] & (1u << ((span - 1) % 8)))) return 0;
        for (unsigned i = 0; i < bytes; i++) mask[i / 8] |= (uint64_t)body[i] << (8 * (i % 8));
    }
    return ETCP_ACK_REPEAT_HEADER_SIZE + bytes;
}

unsigned etcp_ack_repeat_section_size(const uint8_t* data, unsigned len) {
    uint64_t mask[REPEAT_WORDS];
    return repeat_decode(data, len, mask);
}

int etcp_ack_repeat_supported(const struct ETCP_LINK* link) {
    return link->conn && !link->is_tcp && !link->conn->is_tcp && !link->send_hook;
}

void etcp_ack_repeat_sent(struct ETCP_LINK* link, uint64_t ordinal) {
    if (ordinal <= link->feedback_floor || ordinal <= link->feedback_sent[3].ordinal) return;
    for (unsigned i = 0; i < 3; i++) link->feedback_sent[i] = link->feedback_sent[i+1];
    link->feedback_sent[3].ordinal = ordinal;
    link->feedback_sent[3].sent_us = link->ack_repeat_rx ? get_time_us() : 0;
}

void etcp_ack_repeat_carrier_reset(struct ETCP_LINK* link) {
    if (link->ack_repeat_rx) u_free(link->ack_repeat_rx);
    link->ack_repeat_rx = NULL; link->ack_repeat_rx_disabled = 0;
    link->feedback_floor = link->feedback_ordinal;
    memset(link->feedback_sent, 0, sizeof(link->feedback_sent));
}

static void repeat_archive(struct ETCP_LINK* link, uint64_t serial, uint64_t ordinal) {
    if (!serial || serial >> 32 != link->rx_order.stream || link->ack_repeat_rx_disabled) return;
    struct ETCP_ACK_REPEAT_RX* rx = link->ack_repeat_rx;
    if (!rx) {
        rx = link->ack_repeat_rx = u_calloc(1, sizeof(*rx));
        if (!rx) {
            link->ack_repeat_rx_disabled = 1;
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT RX archive allocation failed path=%u; using ordinary ACKs",
                link->etcp->log_name, link->local_link_id);
            return;
        }
    }
    if (rx->high >> 32 != serial >> 32) {
        rx->low = rx->high = serial; rx->next = rx->end = 0;
    }
    if (serial < rx->high && rx->high - serial >= REPEAT_HISTORY) return;
    if (serial < rx->low) rx->low = serial;
    if (serial > rx->high) rx->high = serial;
    unsigned slot = (unsigned)serial & (REPEAT_HISTORY - 1);
    rx->slot[slot].serial = serial; rx->slot[slot].ordinal = ordinal;
}

static unsigned repeat_encode_runs(const uint64_t* mask, unsigned span, uint8_t* out, unsigned max) {
    unsigned bytes = 0;
    for (unsigned pos = 0, value = 1; pos < span; value ^= 1) {
        unsigned end = repeat_run_end(mask, pos, span, value), run = end - pos;
        unsigned length = run <= UINT8_MAX ? 1 : 3;
        if (length > max - bytes) return 0;
        if (length == 1) out[bytes] = run;
        else { out[bytes] = 0; repeat_write(out + bytes + 1, run, 2); }
        bytes += length; pos = end;
    }
    return bytes;
}

unsigned etcp_ack_repeat_snapshot(struct ETCP_DGRAM* dgram, uint8_t* out, unsigned room, uint64_t now_us) {
    struct ETCP_LINK* link = dgram->link;
    struct ETCP_ACK_REPEAT_RX* rx = link->ack_repeat_rx;
    // Если четыре отправки занимают весь запас в 20% RTT, обход архива может опоздать к RTO.
    // К очередной группе ACK сразу прикладываем свежую часть списка. Срок отправки не меняем.
    uint64_t first_us = link->feedback_sent[0].sent_us;
    uint32_t ref = link->forward_rx.ref_us;
    int sparse = dgram->ack_count && ref && first_us && now_us > first_us && now_us-first_us > ref/5 &&
                 etcp_rx_low_jitter(link, now_us);
    int recent = sparse || (link->ack_group && link->rx_order.reordered >= ETCP_LINK_REORDER_LIMIT);
    uint64_t through = link->feedback_sent[recent ? 3 : 0].ordinal;
    if (!dgram->feedback_ordinal || !rx || !through || room <= ETCP_ACK_REPEAT_HEADER_SIZE ||
        rx->high >> 32 != link->rx_order.stream || now_us - rx->last_emit_us < REPEAT_INTERVAL_US) return 0;
    uint64_t low = rx->high - rx->low < REPEAT_HISTORY ? rx->low : rx->high - (REPEAT_HISTORY - 1);
    uint64_t end = rx->end, start = rx->next;
    if (recent) {
        if (!dgram->ack_count) return 0;
        unsigned span = 64; // Две полные группы по 32 записи, в том числе при штатном таймере.
        if ((room - ETCP_ACK_REPEAT_HEADER_SIZE) * 8 < span) span = (room - ETCP_ACK_REPEAT_HEADER_SIZE) * 8;
        end = rx->high;
        start = end - low < span ? low : end - (span - 1);
    } else {
        through--;
        if (!start || start > end || end < low) { start = low; end = rx->high; }
        if (start < low) start = low;
    }
    unsigned scan = end - start < ETCP_ACK_REPEAT_SPAN ? (unsigned)(end - start + 1) : ETCP_ACK_REPEAT_SPAN;
    uint64_t mask[REPEAT_WORDS] = {0};
    unsigned first = scan, span = 0;
    for (unsigned i = 0; i < scan; i++) {
        uint64_t serial = start + i;
        unsigned slot = (unsigned)serial & (REPEAT_HISTORY - 1);
        if (rx->slot[slot].serial != serial || rx->slot[slot].ordinal > through) continue;
        if (first == scan) first = i;
        span = i - first + 1;
        mask[(span - 1) / 64] |= UINT64_C(1) << ((span - 1) % 64);
    }
    dgram->ack_repeat_next = start + scan; dgram->ack_repeat_end = end;
    if (!span) return 0;
    unsigned bytes = (span + 7) / 8, body_room = room - ETCP_ACK_REPEAT_HEADER_SIZE;
    unsigned max_runs = bytes - 1 < body_room ? bytes - 1 : body_room;
    uint8_t* body = out + ETCP_ACK_REPEAT_HEADER_SIZE;
    unsigned runs = repeat_encode_runs(mask, span, body, max_runs);
    if (!runs) {
        if (bytes > body_room) {
            unsigned prefix = body_room * 8;
            unsigned next = repeat_run_end(mask, prefix, span, 0);
            dgram->ack_repeat_next = start + first + next;
            /* Удалить нули с конца префикса, оставив курсор на первом не вместившемся ACK. */
            unsigned word = (prefix - 1) / 64;
            uint64_t bits = mask[word] & repeat_low_bits((prefix - 1) % 64 + 1);
            while (!bits) bits = mask[--word];
            span = 64 * word + 64 - (unsigned)__builtin_clzll(bits);
            mask[word] = bits; bytes = (span + 7) / 8;
            runs = repeat_encode_runs(mask, span, body, bytes - 1);
        }
        if (!runs) for (unsigned i = 0; i < bytes; i++) body[i] = mask[i / 8] >> (8 * (i % 8));
    }
    out[0] = ETCP_SECTION_ACK_REPEAT; repeat_write(out + 1, start + first, 8);
    repeat_write(out + 9, span, 2); out[11] = runs ? REPEAT_RLE | runs : bytes;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT prepared path=%u ordinal=%llu eligible_through=%llu mode=%s cursor=%llu..%llu span=%u",
        link->etcp->log_name, link->local_link_id, (unsigned long long)dgram->feedback_ordinal, (unsigned long long)through,
        sparse ? "sparse" : recent ? "recent" : "archive", (unsigned long long)start,
        (unsigned long long)dgram->ack_repeat_next, span);
    return ETCP_ACK_REPEAT_HEADER_SIZE + (runs ? runs : bytes);
}

static void repeat_commit(struct ETCP_DGRAM* dgram) {
    struct ETCP_LINK* link = dgram->link;
    struct ETCP_ACK_REPEAT_RX* rx = link->ack_repeat_rx;
    if (!dgram->feedback_ordinal) return;
    link->feedback_ordinal = dgram->feedback_ordinal;
    if (!rx || !dgram->ack_repeat_end) return;
    rx->next = dgram->ack_repeat_next; rx->end = dgram->ack_repeat_end;
    if (!dgram->ack_repeat_offset) return;
    const uint8_t* data = dgram->data + dgram->ack_repeat_offset;
    uint64_t mask[REPEAT_WORDS];
    unsigned size = repeat_decode(data, dgram->data_len - dgram->ack_repeat_offset, mask);
    if (!size) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] invalid local ACK_REPEAT commit path=%u offset=%u len=%u",
            link->etcp->log_name, link->local_link_id, dgram->ack_repeat_offset, dgram->data_len);
        return;
    }
    uint64_t first = repeat_read(data + 1, 8);
    unsigned count = 0;
    for (unsigned i = 0; i < REPEAT_WORDS; i++) for (uint64_t bits = mask[i]; bits; bits &= bits - 1) {
        unsigned slot = (unsigned)(first + i * 64 + __builtin_ctzll(bits)) & (REPEAT_HISTORY - 1);
        rx->slot[slot].ordinal = dgram->feedback_ordinal; count++;
    }
    rx->last_emit_us = get_time_us();
    link->etcp->diagnostic_ack_repeat_sections++; link->etcp->diagnostic_ack_repeat_wire_bytes += size;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT submitted path=%u ordinal=%llu first=%llu count=%u bytes=%u codec=%s",
        link->etcp->log_name, link->local_link_id, (unsigned long long)dgram->feedback_ordinal, (unsigned long long)first,
        count, size, data[11] & REPEAT_RLE ? "runs" : "bitmap");
}

static void repeat_index_put(struct ETCP_ACK_REPEAT_TX* tx, struct ETCP_TX_ATTEMPT* attempt) {
    unsigned slot = (unsigned)attempt->link_serial & (tx->size - 1);
    tx->slot[slot] = attempt; tx->occupied[slot / 64] |= UINT64_C(1) << (slot % 64);
}

static void repeat_index_add(struct ETCP_LINK* link, struct ETCP_TX_ATTEMPT* attempt) {
    struct ETCP_ACK_REPEAT_TX* tx = link->ack_repeat_tx;
    unsigned size = tx ? tx->size : ETCP_ACK_REPEAT_SPAN, wanted = size;
    struct ETCP_TX_ATTEMPT* other = tx ? tx->slot[(unsigned)attempt->link_serial & (size - 1)] : NULL;
    if (other) {
        unsigned diff = (unsigned)(other->link_serial ^ attempt->link_serial);
        while (!(diff & (wanted - 1)) && wanted < REPEAT_INDEX_MAX) wanted *= 2;
    }
    if ((!tx || size != wanted) && !link->ack_repeat_tx_warned) {
        struct ETCP_ACK_REPEAT_TX* larger = u_calloc(1, sizeof(*larger) + wanted * sizeof(*larger->slot));
        if (larger) {
            larger->size = wanted;
            if (tx) {
                for (unsigned i = 0; i < size; i++) if (tx->slot[i]) repeat_index_put(larger, tx->slot[i]);
                u_free(tx);
            }
            tx = link->ack_repeat_tx = larger; other = tx->slot[(unsigned)attempt->link_serial & (wanted - 1)];
        } else {
            link->ack_repeat_tx_warned = 1;
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT TX index allocation failed path=%u wanted=%u; ordinary ACK still active",
                link->etcp->log_name, link->local_link_id, wanted);
        }
    }
    if (!tx) return;
    if (other && !link->ack_repeat_tx_warned) {
        link->ack_repeat_tx_warned = 1;
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT TX index collision path=%u size=%u old=%llu new=%llu; old attempt unindexed",
            link->etcp->log_name, link->local_link_id, tx->size, (unsigned long long)other->link_serial, (unsigned long long)attempt->link_serial);
    }
    repeat_index_put(tx, attempt);
}

static void repeat_index_remove(struct ETCP_LINK* link, const struct ETCP_TX_ATTEMPT* attempt) {
    struct ETCP_ACK_REPEAT_TX* tx = link->ack_repeat_tx;
    if (!tx) return;
    unsigned slot = (unsigned)attempt->link_serial & (tx->size - 1);
    if (tx->slot[slot] != attempt) return;
    tx->slot[slot] = NULL; tx->occupied[slot / 64] &= ~(UINT64_C(1) << (slot % 64));
}

/* Очистить полуинтервал в bitmap. Только края требуют побитовой записи. */
static void bitmap_clear_range(uint8_t* bits, unsigned first, unsigned end) {
    while (first < end && first % 8) bitmap_clear(bits, first++);
    if (end - first >= 8) {
        memset(bits + first / 8, 0, (end - first) / 8);
        first = end - end % 8;
    }
    while (first < end) bitmap_clear(bits, first++);
}

static void data_history_reset(struct ETCP_LINK* link) {
    if (link->data_history) u_free(link->data_history);
    link->data_history = NULL;
    link->data_history_unavailable = 0;
}

/* Добавляем пару в порядке отправки. Отрицательный интервал RX означает обгон пакета. */
static void data_history_pair(struct ETCP_DATA_HISTORY* h, struct etcp_jitter_sample* sample, unsigned first, unsigned second) {
    if (!bitmap_test(h->present, first) || !bitmap_test(h->present, second)) return;
    int64_t rx = h->receive_us[second] - h->receive_us[first];
    uint32_t tx = (uint16_t)(h->send_tb[second] - h->send_tb[first]) * 100u;
    if (tx > DATA_TIMING_MAX_GAP_US || rx > DATA_TIMING_MAX_GAP_US || rx < -(int64_t)DATA_TIMING_MAX_GAP_US) return;
    int64_t delta = rx - tx;
    h->sum_us += delta < 0 ? -delta : delta;
    if (rx < -(int64_t)h->lag_us) h->lag_us = -rx > REORDER_MAX_US ? REORDER_MAX_US : (uint32_t)-rx;
    h->pairs++;
    if (tx <= 1000000 && rx >= -1000000 && rx <= 1000000) {
        sample->pairs++;
        sample->up += delta > JITTER_JUMP_US;
        sample->down += delta < -(int64_t)JITTER_JUMP_US;
    }
}

static const char* const jitter_names[] = {"unknown", "low", "spike", "random", "levels"};

/* relTT (Relative Transit Time) = RX − TX. Вычитаем relTT старшего номера, чтобы сократить постоянное смещение часов.
 * Берём и обогнанные DATA, иначе на пути с двумя задержками почти все измерения окажутся на быстром уровне. */
static void data_history_profile(struct ETCP_LINK* link, uint64_t now) {
    struct ETCP_DATA_HISTORY* h = link->data_history;
    enum { CENTER = 128 };
    uint8_t hist[2 * CENTER + 1] = {0};
    uint16_t bins[ETCP_JITTER_SAMPLES];
    unsigned head = h->head % ETCP_DATA_HISTORY_SIZE, count = 0, pairs = 0, up = 0, down = 0;
    int64_t min_rx = 0, max_rx = 0; // Ноль соответствует head. RX могут поступать не по порядку.
    /* За время обгона может прийти гораздо больше 128 DATA. Срез по старшим номерам
     * теряет весь медленный путь. Для квантилей отбираем последние приходы обоих путей. */
    for (unsigned i = 0; i < h->recent_count; i++) {
        unsigned index = (h->recent_next + ETCP_JITTER_SAMPLES - 1 - i) % ETCP_JITTER_SAMPLES;
        const struct etcp_jitter_sample* sample = &h->recent[index];
        unsigned number = sample->number;
        unsigned behind = (uint32_t)h->head - number;
        if (behind >= h->span) continue;
        unsigned slot = number % ETCP_DATA_HISTORY_SIZE;
        int64_t rx = h->receive_us[head] - h->receive_us[slot];
        uint32_t tx = (uint16_t)(h->send_tb[head] - h->send_tb[slot]) * 100u;
        if (tx > 1000000 || rx > 1000000 || rx < -1000000) continue;
        if (rx < min_rx) min_rx = rx;
        if (rx > max_rx) max_rx = rx;
        int32_t rel_tt = (int32_t)tx - (int32_t)rx;
        int bin = (rel_tt + CENTER * 1000 + 500) / 1000;
        bins[count] = bin < 0 ? 0 : bin > 2 * CENTER ? 2 * CENTER : bin;
        hist[bins[count]]++; count++;

        pairs += sample->pairs; up += sample->up; down += sample->down;
    }

    /* Ищем разрыв между заполненными корзинами внутри P10..P90. Единичный переход на
     * новую базу и короткая серия задержанных DATA не дают регулярных пересечений. */
    unsigned low = 0, high = 0, last = 0, gap = 0, split = 0, crossings = 0;
    unsigned p01 = 0, p99 = 0;
    for (unsigned i = 0, seen = 0; i <= 2 * CENTER; i++) {
        if (!hist[i]) continue;
        if (seen * 100 < count) p01 = i;
        if (seen * 100 < 99 * count) p99 = i;
        if (seen * 10 < count) low = i;
        if (seen * 10 < 9 * count) high = i;
        if (seen * 10 > count && seen * 10 < 9 * count && i - last > gap) {
            gap = i - last; split = i;
        }
        seen += hist[i]; last = i;
    }
    if (gap >= JITTER_JUMP_US / 1000) {
        for (unsigned i = 1; i < count; i++) crossings += (bins[i] >= split) != (bins[i - 1] >= split);
    }
    unsigned span = (high - low) * 1000;
    h->profile_us = now; h->profile_pending = 0; h->noise_us = h->reorder_us = 0;
    h->profile_samples = count; h->profile_pairs = pairs; h->spread_us = span;
    h->profile_span_us = (uint32_t)(max_rx - min_rx);
    h->jumps_up = up; h->jumps_down = down; h->gap_ms = gap; h->crossings = crossings;
    if (pairs < 20) h->shape = ETCP_JITTER_UNKNOWN;
    else if (up >= 3 && down >= 3 && up * 12 >= pairs && down * 12 >= pairs && span >= JITTER_JUMP_US) {
        h->shape = crossings >= 6 && crossings * 10 >= count ? ETCP_JITTER_LEVELS : ETCP_JITTER_RANDOM;
        h->noise_us = span < 50000 ? span : 50000;
    } else if (up && down && last >= high + JITTER_JUMP_US / 1000) h->shape = ETCP_JITTER_SPIKE;
    else h->shape = ETCP_JITTER_LOW;
    /* Даже частые обгоны с разницей меньше порога скачка могут превысить RTT/4.
     * На уровне потерь учитываем хвосты независимо от классификации шума. */
    if (count >= 20) {
        uint32_t reorder = (p99 - p01) * 1000;
        h->reorder_us = reorder < REORDER_MAX_US ? reorder : REORDER_MAX_US;
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP relTT profile path=%u shape=%s samples=%u pairs=%u up=%u down=%u "
        "p90_p10_us=%u gap_ms=%u crossings=%u noise_us=%u reorder_us=%u rx_span_us=%u", link->etcp->log_name, link->local_link_id,
        jitter_names[h->shape], count, pairs, up, down, span, gap, crossings, h->noise_us, h->reorder_us, h->profile_span_us);
}

static void data_history_report(struct ETCP_LINK* link, uint64_t now) {
    struct ETCP_DATA_HISTORY* h = link->data_history;
    h->last_lag_us = now - h->report_us < DATA_TIMING_MAX_GAP_US ? h->lag_us : 0;
    h->lag_us = 0;
    h->last_pairs = h->pairs;
    h->last_jitter_us = h->pairs ? h->sum_us / h->pairs : 0;
    if (debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_ETCP)) {
        unsigned seen = 0;
        for (unsigned i = 0; i < sizeof(h->present); i++) seen += __builtin_popcount(h->present[i]);
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] UDP DATA jitter path=%u head=%llu interval_us=%llu sample=%s mean_us=%u "
            "pairs=%u late=%u too_old=%u holes=%u span=%u shape=%s rel_tt_noise_us=%u reorder_us=%u max_overtake_us=%u", link->etcp->log_name,
            link->local_link_id, (unsigned long long)h->head,
            (unsigned long long)(now - h->report_us), h->pairs ? "measured" : "none", h->last_jitter_us, h->pairs,
            h->late, h->too_old, h->span - seen, h->span, jitter_names[h->shape], h->noise_us, h->reorder_us, h->last_lag_us);
    }
    h->report_us = now; h->sum_us = 0; h->pairs = h->late = h->too_old = 0;
}

void etcp_rx_data_history(struct ETCP_LINK* link, uint64_t serial, uint16_t stamp, uint64_t received_us) {
    if (!received_us || !etcp_forward_udp(link) || (uint8_t)(serial >> 32) != link->remote_link_id || serial >> 32 < link->rx_order.stream) return;
    const unsigned size = ETCP_DATA_HISTORY_SIZE, slot = serial % size;
    struct ETCP_DATA_HISTORY* h = link->data_history;
    if (!h) {
        if (link->data_history_unavailable) return;
        h = link->data_history = u_calloc(1, sizeof(*h));
        if (!h) {
            link->data_history_unavailable = 1;
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] UDP DATA history unavailable path=%u bytes=%zu",
                link->etcp->log_name, link->local_link_id, sizeof(*h));
            return;
        }
    }
    if (h->head && (serial >> 32) < (h->head >> 32)) return;
    if (h->report_us && received_us >= h->report_us && received_us - h->report_us >= 1000000) data_history_report(link, received_us);
    int new_stream = !h->head || (serial >> 32) != (h->head >> 32);
    unsigned old_head = h->head % size;
    int64_t relative = (int64_t)received_us - (int64_t)h->origin_us;
    if (new_stream || (serial > h->head && (relative - h->receive_us[old_head] > DATA_TIMING_MAX_GAP_US ||
            (uint16_t)(stamp - h->send_tb[old_head]) * 100u > DATA_TIMING_MAX_GAP_US))) {
        // В новом потоке нумерация начинается с 1. После паузы старые номера принадлежат прежней шкале.
        h->span = new_stream ? (uint32_t)serial : 1;
        if (h->span > size) h->span = size;
        memset(h->present, 0, sizeof(h->present));
        h->head = serial; h->origin_us = h->report_us = received_us; relative = 0;
        h->sum_us = 0; h->pairs = h->late = h->too_old = 0;
        h->last_pairs = h->last_jitter_us = h->lag_us = h->last_lag_us = 0;
        h->profile_us = received_us; h->profile_pending = h->noise_us = 0; h->shape = ETCP_JITTER_UNKNOWN;
        h->profile_samples = h->profile_pairs = h->profile_span_us = h->spread_us = h->reorder_us = 0;
        h->gap_ms = h->jumps_up = h->jumps_down = h->crossings = 0;
        h->recent_next = h->recent_count = 0;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP DATA history path=%u first=%llu epoch=%s", link->etcp->log_name,
            link->local_link_id, (unsigned long long)serial, new_stream ? "stream" : "timing-gap");
    } else if (serial > h->head) {
        uint64_t advance = serial - h->head;
        if (advance >= size) memset(h->present, 0, sizeof(h->present));
        else {
            unsigned start = (old_head + 1) % size;
            if (start > slot) { bitmap_clear_range(h->present, start, size); start = 0; }
            bitmap_clear_range(h->present, start, slot + 1);
        }
        h->span = advance + h->span < size ? advance + h->span : size;
        h->head = serial;
    } else {
        if (h->head - serial >= h->span) { h->too_old++; return; }
        if (bitmap_test(h->present, slot)) return;
        h->late++;
    }
    h->send_tb[slot] = stamp; h->receive_us[slot] = relative;
    bitmap_set(h->present, slot);
    struct etcp_jitter_sample* sample = &h->recent[h->recent_next];
    *sample = (struct etcp_jitter_sample){.number = (uint32_t)serial};
    if (h->head - serial + 1 < h->span) data_history_pair(h, sample, (slot + size - 1) % size, slot);
    if (serial < h->head) data_history_pair(h, sample, slot, (slot + 1) % size);
    h->recent_next = (h->recent_next + 1) % ETCP_JITTER_SAMPLES;
    if (h->recent_count < ETCP_JITTER_SAMPLES) h->recent_count++;
    if (++h->profile_pending >= 32 || (received_us >= h->profile_us && received_us - h->profile_us >= 1000000))
        data_history_profile(link, received_us);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP DATA history path=%u serial=%llu send_tb=%u relative_rx_us=%lld", link->etcp->log_name,
        link->local_link_id, (unsigned long long)serial, stamp, (long long)relative);
}

static void rx_gap_clear(struct ETCP_LINK_ORDER* order) {
    memset(order->gaps, 0, sizeof(order->gaps)); order->pending = 0;
}

static void rx_gap_remove(struct ETCP_LINK_ORDER* order, uint32_t number) {
    unsigned bit = number % ETCP_LINK_ORDER_WINDOW;
    order->pending -= bitmap_test(order->gaps, bit);
    bitmap_clear(order->gaps, bit);
}

void etcp_rx_cancel_gap(struct ETCP_LINK* link, uint64_t serial) {
    struct ETCP_LINK_ORDER* order = &link->rx_order;
    uint32_t number = (uint32_t)serial;
    if (serial >> 32 == order->stream && number < order->highest && order->highest - number <= ETCP_LINK_ORDER_WINDOW)
        rx_gap_remove(order, number);
}

static uint32_t rx_gap_first(uint32_t highest) {
    return highest > ETCP_LINK_ORDER_WINDOW ? highest - ETCP_LINK_ORDER_WINDOW : 1;
}

/* Отдельный учёт исходов RX: LOSS_REPORT не ждёт RS и специально считает слишком поздние DATA потерянными. */
#define RX_LOSS_BIN_US 25000u
#define RX_LOSS_BINS ((ETCP_RS_RX_TTL_US + RX_LOSS_BIN_US - 1) / RX_LOSS_BIN_US + 1)
#define RX_REPAIR_SLOTS (ETCP_LINK_SEEN_WINDOW + ETCP_RS_MAX_K)

struct rx_loss_bin {
    uint64_t due;
    uint32_t first, last; // Пропуски, обнаруженные в одном такте, и принятые DATA между ними.
};

struct ETCP_RX_LOSS_STATS {
    struct rx_loss_bin bins[RX_LOSS_BINS];
    uint32_t repaired[RX_REPAIR_SLOTS]; // Точные метки ремонта, в том числе DATA впереди физического highest.
    uint32_t settled; // Последний номер, для которого уже не меняем исход.
    unsigned head, count;
};

static struct ETCP_RX_LOSS_STATS* rx_loss_stats_get(struct ETCP_LINK* link) {
    if (!link->rx_loss_stats && !link->rx_loss_stats_unavailable) {
        link->rx_loss_stats = u_calloc(1, sizeof(*link->rx_loss_stats));
        if (!link->rx_loss_stats) {
            link->rx_loss_stats_unavailable = 1;
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate receive loss statistics path=%u stream=%u",
                link->etcp->log_name, link->local_link_id, link->rx_order.stream);
        }
    }
    return link->rx_loss_stats;
}

/* Пока кольцо seen ещё не сдвинуто, принятые оригиналы и восстановленные номера исключаются по отдельности. */
static void rx_loss_stats_count(struct ETCP_LINK* link, uint32_t first, uint32_t last) {
    struct ETCP_RX_LOSS_STATS* stats = link->rx_loss_stats;
    const struct ETCP_LINK_ORDER* order = &link->rx_order;
    uint64_t limit = (uint64_t)order->highest + ETCP_RS_MAX_K;
    uint64_t lost = last > limit ? last - limit : 0;
    if (limit > last) limit = last;
    for (uint64_t number = first; number <= limit; number++) {
        if (number <= order->highest && bitmap_test(order->seen, number % ETCP_LINK_SEEN_WINDOW)) continue;
        if (stats->repaired[number % RX_REPAIR_SLOTS] != number) lost++;
    }
    stats->settled = last;
    link->diagnostic_rx_unrepaired += lost; link->etcp->diagnostic_rx_unrepaired += lost;
    if (lost) DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] RX losses settled path=%u stream=%u range=%u..%u unrepaired=%llu",
        link->etcp->log_name, link->local_link_id, order->stream, first, last, (unsigned long long)lost);
}

/* При заполнении кольца закрываем только вытесняемые номера, пока для них ещё доступны биты прихода. */
static void rx_loss_stats_finish(struct ETCP_LINK* link, uint64_t now, uint32_t keep_from) {
    struct ETCP_RX_LOSS_STATS* stats = link->rx_loss_stats;
    if (!stats) return;
    while (stats->count) {
        struct rx_loss_bin* bin = &stats->bins[stats->head];
        if (bin->due > now && bin->first >= keep_from) break;
        uint32_t last = bin->due > now && bin->last >= keep_from ? keep_from - 1 : bin->last;
        if (bin->due > now) DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] RX loss range aged out path=%u range=%u..%u",
            link->etcp->log_name, link->local_link_id, bin->first, last);
        rx_loss_stats_count(link, bin->first, last);
        if (last < bin->last) { bin->first = last + 1; break; }
        stats->head = (stats->head + 1) % RX_LOSS_BINS; stats->count--;
    }
}

void etcp_rx_loss_stats_flush(struct ETCP_LINK* link, uint64_t now_us) {
    rx_loss_stats_finish(link, now_us, 0);
}

static void rx_loss_stats_reset(struct ETCP_LINK* link) {
    etcp_rx_loss_stats_flush(link, UINT64_MAX); // При смене поколения эти номера уже не будут восстановлены.
    u_free(link->rx_loss_stats); link->rx_loss_stats = NULL; link->rx_loss_stats_unavailable = 0;
}

static void rx_loss_stats_advance(struct ETCP_LINK* link, uint32_t previous, uint32_t number, uint64_t now) {
    uint32_t keep_from = number >= ETCP_LINK_SEEN_WINDOW ? number - ETCP_LINK_SEEN_WINDOW + 1 : 1;
    rx_loss_stats_finish(link, now, keep_from);
    if (number - previous <= 1) return;
    struct ETCP_RX_LOSS_STATS* stats = rx_loss_stats_get(link);
    if (!stats) return;
    uint32_t first = previous + 1, last = number - 1;
    if (first < keep_from) { rx_loss_stats_count(link, first, keep_from - 1); first = keep_from; }
    uint64_t due = now - now % RX_LOSS_BIN_US + RX_LOSS_BIN_US + ETCP_RS_RX_TTL_US;
    if (stats->count) {
        struct rx_loss_bin* tail = &stats->bins[(stats->head + stats->count - 1) % RX_LOSS_BINS];
        if (tail->due == due) { tail->last = last; return; }
    }
    if (stats->count == RX_LOSS_BINS) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] RX loss bins full path=%u range=%u..%u", link->etcp->log_name,
            link->local_link_id, first, last);
        return;
    }
    stats->bins[(stats->head + stats->count++) % RX_LOSS_BINS] = (struct rx_loss_bin){due, first, last};
}

void etcp_rx_note_rs_repair(struct ETCP_LINK* link, uint64_t serial, uint64_t now_us) {
    uint32_t number = (uint32_t)serial;
    const struct ETCP_LINK_ORDER* order = &link->rx_order;
    if (serial >> 32 != order->stream || (number <= order->highest &&
        (order->highest - number >= ETCP_LINK_SEEN_WINDOW || bitmap_test(order->seen, number % ETCP_LINK_SEEN_WINDOW)))) return;
    etcp_rx_loss_stats_flush(link, now_us);
    struct ETCP_RX_LOSS_STATS* stats = rx_loss_stats_get(link);
    if (!stats || number <= stats->settled) return;
    uint32_t* tag = &stats->repaired[number % RX_REPAIR_SLOTS];
    if (*tag == number) return;
    *tag = number; link->diagnostic_rx_repaired++; link->etcp->diagnostic_rx_repaired++;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] RX loss repaired path=%u serial=%llu", link->etcp->log_name,
        link->local_link_id, (unsigned long long)serial);
}

/* Активные выборки покрывают окно дедупликации, включая неполные края. */
#define LOSS_RX_WINDOWS (ETCP_LINK_SEEN_WINDOW / ETCP_LOSS_WINDOW_PACKETS + 2)

struct loss_window {
    uint64_t* arrivals; // Время первого приёма + 1, 0 для не полученного номера. NULL для полностью пустого окна.
    uint64_t proof_us;  // Время первого DATA, подтвердившего последнее число окна, в той же шкале.
    uint32_t grace_us;  // Наибольший допуск с запасом за время сбора. После публикации маска неизменна.
    uint32_t base_grace_us; // Обычный допуск без поправки на relTT в тот же момент.
    uint16_t count;     // Число уникальных приходов в окне.
    uint8_t invalid;    // Не публиковать, если OOM помешал сохранить времена.
};

struct ETCP_LOSS_RX {
    /* Последний готовый отчёт остаётся в мониторе и после отправки ACK. */
    uint32_t last_end, last_base_us, last_cutoff_us;
    uint16_t last_missing, last_late;
    uint64_t overflow_us; // Начало интервала подавления повторных предупреждений о переполнении.
    uint32_t dropped_reports, last_dropped_end; // Ещё не показанные вытеснения и граница последнего окна.
    uint64_t next;  // Следующее замеряемое окно от 1; может выйти за UINT32_MAX после последнего окна.
    uint32_t sealed; // Последнее окно с подтверждённой границей, от 1.
    struct loss_window windows[LOSS_RX_WINDOWS];
    uint64_t* spare; // Переиспользуем память обычного (непереставленного) потока между соседними окнами.
    struct ETCP_LOSS_SAMPLE ready[ETCP_LOSS_HISTORY_SIZE]; // Очередь для обычных ACK, не история отправителя.
    unsigned head, count;
};

static void loss_window_clear(struct ETCP_LOSS_RX* rx, struct loss_window* window) {
    if (window->arrivals) {
        if (rx->spare) u_free(window->arrivals);
        else rx->spare = window->arrivals;
    }
    *window = (struct loss_window){0};
}

/* Переполнение очереди отчётов не означает потери самих DATA. Первое предупреждение сразу,
 * затем сводка за секунду и остаток при сбросе. В trace видны все вытесненные окна. */
static void rx_loss_report_drops(const struct ETCP_LINK* link, struct ETCP_LOSS_RX* rx) {
    if (!rx->dropped_reports) return;
    DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] loss report queue full path=%u capacity=%u dropped_reports=%u last_dropped_end=%u",
        link->etcp->log_name, link->local_link_id, ETCP_LOSS_HISTORY_SIZE, rx->dropped_reports, rx->last_dropped_end);
    rx->dropped_reports = 0;
}

static void rx_loss_reset(struct ETCP_LINK* link) {
    struct ETCP_LOSS_RX* rx = link->loss_rx;
    if (rx) {
        rx_loss_report_drops(link, rx);
        for (unsigned i = 0; i < LOSS_RX_WINDOWS; i++) loss_window_clear(rx, &rx->windows[i]);
        if (rx->spare) u_free(rx->spare);
        u_free(rx); link->loss_rx = NULL;
    }
    link->loss_rx_unavailable = 0;
}

static void rx_loss_drop_ready(struct ETCP_LOSS_RX* rx, unsigned count) {
    rx->head = (rx->head + count) % ETCP_LOSS_HISTORY_SIZE; rx->count -= count;
}

const struct ETCP_LOSS_SAMPLE* etcp_rx_loss_peek(const struct ETCP_LINK* link, unsigned index) {
    const struct ETCP_LOSS_RX* rx = link->loss_rx;
    return rx && index < rx->count ? &rx->ready[(rx->head + index) % ETCP_LOSS_HISTORY_SIZE] : NULL;
}

static void rx_loss_publish(struct ETCP_LINK* link, struct ETCP_LOSS_RX* rx, const struct loss_window* window) {
    uint32_t end = rx->next * ETCP_LOSS_WINDOW_PACKETS;
    unsigned lost = 0, late = 0, run = 0, max_run = 0;
    uint64_t newer = window->proof_us;
    struct ETCP_LOSS_SAMPLE sample = {.end_serial = ((uint64_t)link->rx_order.stream << 32) | end};
    for (unsigned i = ETCP_LOSS_WINDOW_PACKETS; i > 0; i--) {
        uint64_t at = window->arrivals ? window->arrivals[i - 1] : 0;
        if (!at || (at >= newer && at - newer >= window->grace_us)) {
            lost++; late += !!at;
            bitmap_set(sample.mask, i - 1);
            if (++run > max_run) max_run = run;
        } else run = 0;
        if (at && at < newer) newer = at;
    }
    if (rx->count == ETCP_LOSS_HISTORY_SIZE) {
        rx->last_dropped_end = (uint32_t)rx->ready[rx->head].end_serial;
        rx->dropped_reports++;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] loss report evicted path=%u end=%u",
            link->etcp->log_name, link->local_link_id, rx->last_dropped_end);
        rx_loss_drop_ready(rx, 1);
    }
    if (rx->dropped_reports && (!rx->overflow_us || window->proof_us >= rx->overflow_us + 1000000)) {
        rx_loss_report_drops(link, rx);
        rx->overflow_us = window->proof_us;
    }
    unsigned pos = (rx->head + rx->count++) % ETCP_LOSS_HISTORY_SIZE;
    sample.lost = lost; sample.max_run = max_run; rx->ready[pos] = sample;
    rx->last_end = end; rx->last_base_us = window->base_grace_us; rx->last_cutoff_us = window->grace_us;
    rx->last_missing = lost - late; rx->last_late = late;
    forward_loss_window(link, window->count && newer ? newer - 1 : 0, lost - late, late);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] DATA loss measured path=%u stream=%u range=%u..%u lost=%u missing=%u late=%u run=%u cutoff_us=%u",
        link->etcp->log_name, link->local_link_id, link->rx_order.stream, end - ETCP_LOSS_WINDOW_PACKETS + 1,
        end, lost, lost - late, late, max_run, window->grace_us);
}

static void rx_loss_finish(struct ETCP_LINK* link, struct ETCP_LOSS_RX* rx, uint64_t now) {
    while (rx->next <= rx->sealed) {
        struct loss_window* window = &rx->windows[rx->next % LOSS_RX_WINDOWS];
        if (!window->invalid) {
            if (window->count != ETCP_LOSS_WINDOW_PACKETS && (now < window->proof_us || now - window->proof_us < window->grace_us)) break;
            rx_loss_publish(link, rx, window);
        } else forward_loss_window(link, 0, 0, 0);
        loss_window_clear(rx, window); rx->next++;
    }
}

static void rx_loss_note_data(struct ETCP_LINK* link, uint32_t number, uint64_t now_us) {
    if (link->loss_rx_unavailable) return;
    struct ETCP_LOSS_RX* rx = link->loss_rx;
    if (!rx) {
        rx = link->loss_rx = u_calloc(1, sizeof(*rx));
        if (!rx) {
            link->loss_rx_unavailable = 1;
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate DATA loss tracker path=%u stream=%u",
                link->etcp->log_name, link->local_link_id, link->rx_order.stream);
            return;
        }
        rx->next = 1;
    }
    uint64_t now = now_us + 1;
    uint32_t block = (number - 1) / ETCP_LOSS_WINDOW_PACKETS + 1;
    if (block < rx->next) { rx_loss_finish(link, rx, now); return; }
    if (block - rx->next >= LOSS_RX_WINDOWS) {
        rx_loss_finish(link, rx, now);
        uint32_t floor = block - LOSS_RX_WINDOWS + 1;
        if (rx->next < floor) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] DATA loss range evicted path=%u stream=%u windows=%u..%u",
                link->etcp->log_name, link->local_link_id, link->rx_order.stream, (uint32_t)rx->next, floor - 1);
            unsigned clear = floor - rx->next;
            if (clear > LOSS_RX_WINDOWS) clear = LOSS_RX_WINDOWS;
            for (unsigned i = 0; i < clear; i++) loss_window_clear(rx, &rx->windows[(rx->next + i) % LOSS_RX_WINDOWS]);
            rx->next = floor;
            if (rx->sealed < floor - 1) rx->sealed = floor - 1;
        }
    }
    struct loss_window* window = &rx->windows[block % LOSS_RX_WINDOWS];
    if (!window->arrivals && !window->invalid) {
        size_t bytes = ETCP_LOSS_WINDOW_PACKETS * sizeof(*window->arrivals);
        if (rx->spare) {
            window->arrivals = rx->spare; rx->spare = NULL;
            memset(window->arrivals, 0, bytes);
        } else window->arrivals = u_calloc(1, bytes);
        if (!window->arrivals) {
            window->invalid = 1;
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot retain DATA loss window path=%u stream=%u window=%u",
                link->etcp->log_name, link->local_link_id, link->rx_order.stream, block);
        }
    }
    if (window->arrivals) {
        window->arrivals[(number - 1) % ETCP_LOSS_WINDOW_PACKETS] = now; window->count++;
    }
    const struct ETCP_DATA_HISTORY* h = link->data_history;
    int fresh = data_history_fresh(h, (uint64_t)link->rx_order.stream << 32, now_us);
    /* К концу серии прибывают только медленные DATA. Сужение разброса у хвоста
     * не может сократить уже измеренный допуск для этого же окна. */
    if (fresh) {
        uint32_t grace = data_reorder_us(h, link->rx_order.reordered >= ETCP_LINK_REORDER_LIMIT) + LOSS_MARGIN_US;
        if (grace > window->grace_us) window->grace_us = grace;
    }
    uint32_t sealed = number / ETCP_LOSS_WINDOW_PACKETS;
    if (sealed > rx->sealed) {
        uint32_t rtt = (uint32_t)link->rtt_last * 100;
        if (link->data_rtt_us > rtt) rtt = link->data_rtt_us;
        uint32_t grace = rtt / 4;
        /* На длинном упорядоченном пути полный RTT не определяет время перестановки соседей. */
        if (grace > 2000 && etcp_rx_low_jitter(link, now_us) && h->reorder_us <= 3000)
            grace = 2000;
        while (rx->sealed < sealed) {
            struct loss_window* done = &rx->windows[++rx->sealed % LOSS_RX_WINDOWS];
            /* До первых запоздавших DATA виден только быстрый путь. Сохраняем резерв на
             * старте и при аномальном числе дыр на прежде упорядоченном пути. */
            unsigned holes = ETCP_LOSS_WINDOW_PACKETS - done->count;
            const struct ETCP_FORWARD_RX* forward = &link->forward_rx;
            int unusual = holes * 4 >= ETCP_LOSS_WINDOW_PACKETS ||
                (forward->loss_count >= 8 && holes >= ETCP_LINK_REORDER_LIMIT && !forward->missing_p95);
            uint32_t wait = grace;
            if (fresh && wait < REORDER_MAX_US && (now_us < h->origin_us + REORDER_MAX_US ||
                (unusual && holes > link->rx_order.reordered))) wait = REORDER_MAX_US;
            done->proof_us = now; done->base_grace_us = rtt / 4 + LOSS_MARGIN_US;
            if (wait + LOSS_MARGIN_US > done->grace_us) done->grace_us = wait + LOSS_MARGIN_US;
        }
    }
    rx_loss_finish(link, rx, now);
}

int etcp_tx_loss_record(struct ETCP_LINK* link, uint64_t end_serial, unsigned lost, unsigned max_run, const uint8_t* mask) {
    uint32_t end = (uint32_t)end_serial;
    if (end_serial >> 32 != link->tx_link_serial >> 32 || !link->tx_link_serial) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] loss report stale path=%u end_serial=%llu tx_serial=%llu",
            link->etcp->log_name, link->local_link_id, (unsigned long long)end_serial, (unsigned long long)link->tx_link_serial);
        return 0;
    }
    if (!end || end % ETCP_LOSS_WINDOW_PACKETS || end_serial > link->tx_link_serial ||
        !mask || lost > ETCP_LOSS_WINDOW_PACKETS || max_run > lost || !!max_run != !!lost ||
        (lost == ETCP_LOSS_WINDOW_PACKETS && max_run != lost)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid DATA loss report path=%u end=%u sent=%u lost=%u run=%u",
            link->etcp->log_name, link->local_link_id, end, (uint32_t)link->tx_link_serial, lost, max_run);
        return 0;
    }
    unsigned next = link->loss_history_next;
    unsigned last = (next + ETCP_LOSS_HISTORY_SIZE - 1) % ETCP_LOSS_HISTORY_SIZE;
    uint64_t previous = link->loss_history_count ? link->loss_history[last].end_serial : 0;
    if (end_serial <= previous) return 0;
    unsigned actual = 0, run = 0, longest = 0;
    for (unsigned i = 0; i < ETCP_LOSS_WINDOW_PACKETS; i++) {
        if (!bitmap_test(mask, i)) { run = 0; continue; }
        actual++;
        if (++run > longest) longest = run;
    }
    if (actual != lost || longest != max_run ||
        (ETCP_LOSS_WINDOW_PACKETS % 8 && (mask[ETCP_LOSS_MASK_BYTES - 1] >> (ETCP_LOSS_WINDOW_PACKETS % 8)))) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid DATA loss bitmap path=%u end=%u lost=%u/%u run=%u/%u",
            link->etcp->log_name, link->local_link_id, end, lost, actual, max_run, longest);
        return 0;
    }
    link->loss_history[next] = (struct ETCP_LOSS_SAMPLE){
        .end_serial = end_serial, .lost = lost, .max_run = max_run, .reported_us = get_time_us()
    };
    memcpy(link->loss_history[next].mask, mask, ETCP_LOSS_MASK_BYTES);
    link->loss_history_next = (next + 1) % ETCP_LOSS_HISTORY_SIZE;
    if (link->loss_history_count < ETCP_LOSS_HISTORY_SIZE) link->loss_history_count++;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] DATA loss stored path=%u stream=%u range=%u..%u lost=%u run=%u skipped_windows=%u history=%u",
        link->etcp->log_name, link->local_link_id, (unsigned)(end_serial >> 32),
        end - ETCP_LOSS_WINDOW_PACKETS + 1, end, lost, max_run,
        (end - (uint32_t)previous) / ETCP_LOSS_WINDOW_PACKETS - 1, link->loss_history_count);
    return 1;
}

void etcp_rx_set_remote_link_id(struct ETCP_LINK* link, uint8_t id) {
    if (link->remote_link_id == id) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] DATA peer path changed path=%u old=%u new=%u",
        link->etcp->log_name, link->local_link_id, link->remote_link_id, id);
    link->remote_link_id = id;
    data_history_reset(link);
    etcp_ack_repeat_carrier_reset(link);
    etcp_rs_rx_reset(link);
    rx_loss_stats_reset(link);
    rx_loss_reset(link);
    link->forward_rx = (struct ETCP_FORWARD_RX){0};
    memset(&link->rx_order, 0, sizeof(link->rx_order));
}

void etcp_rx_note_data(struct ETCP_LINK* link, uint64_t serial) {
    etcp_rx_note_data_at(link, serial, get_time_us());
}

void etcp_rx_note_data_at(struct ETCP_LINK* link, uint64_t serial, uint64_t now_us) {
    struct ETCP_LINK_ORDER* order = &link->rx_order;
    struct ETCP_CONN* conn = link->etcp;
    uint32_t stream = serial >> 32, number = (uint32_t)serial;
    if ((!link->is_tcp && (uint8_t)stream != link->remote_link_id) || stream < order->stream) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] DATA order skipped path=%u peer=%u stream=%u current=%u number=%u",
            conn->log_name, link->local_link_id, link->remote_link_id, stream, order->stream, number);
        return;
    }
    if (stream != order->stream) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] DATA order baseline path=%u stream=%u previous=%u number=%u",
            conn->log_name, link->local_link_id, stream, order->stream, number);
        rx_loss_stats_reset(link); rx_loss_reset(link);
        etcp_rs_rx_generation(link, stream);
        memset(order, 0, sizeof(*order)); order->stream = stream;
        rx_loss_stats_advance(link, 0, number, now_us);
        order->highest = number;
    } else if (number > order->highest) {
        rx_loss_stats_advance(link, order->highest, number, now_us);
    } else {
        etcp_rx_loss_stats_flush(link, now_us);
    }
    uint32_t previous = order->highest;
    unsigned seen_bit = number % ETCP_LINK_SEEN_WINDOW;
    if (number > previous) {
        uint32_t advance = number - previous;
        if (advance >= ETCP_LINK_SEEN_WINDOW) memset(order->seen, 0, sizeof(order->seen));
        else {
            unsigned start = (previous + 1) % ETCP_LINK_SEEN_WINDOW;
            if (start > seen_bit) {
                bitmap_clear_range(order->seen, start, ETCP_LINK_SEEN_WINDOW); start = 0;
            }
            bitmap_clear_range(order->seen, start, seen_bit + 1);
        }
        if (advance >= ETCP_LINK_ORDER_WINDOW) rx_gap_clear(order);
        else for (uint32_t id = rx_gap_first(previous); order->pending && id < rx_gap_first(number); id++) rx_gap_remove(order, id);
        order->highest = number;
    } else if (previous - number >= ETCP_LINK_SEEN_WINDOW || bitmap_test(order->seen, seen_bit)) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] DATA order stale/duplicate path=%u stream=%u number=%u max=%u",
            conn->log_name, link->local_link_id, stream, number, previous);
        return;
    }
    bitmap_set(order->seen, seen_bit);
    rx_loss_note_data(link, number, now_us);
    int late = number < previous, was_ordered = order->reordered < ETCP_LINK_REORDER_LIMIT;
    if (late && previous - number <= ETCP_LINK_ORDER_WINDOW) rx_gap_remove(order, number);
    unsigned pos = order->next_sample;
    order->reordered -= bitmap_test(order->arrivals, pos);
    if (late) { bitmap_set(order->arrivals, pos); order->reordered++; }
    else bitmap_clear(order->arrivals, pos);
    order->next_sample = (pos + 1) % ETCP_LINK_ORDER_WINDOW;
    if (order->samples < ETCP_LINK_ORDER_WINDOW) order->samples++;
    int ordered = order->reordered < ETCP_LINK_REORDER_LIMIT;
    if (ordered != was_ordered) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] DATA order path=%u stream=%u late=%u/%u GAP=%s pending=%u",
            conn->log_name, link->local_link_id, stream, order->reordered, order->samples, ordered ? "fast" : "conditional", order->pending);
        if (!ordered) {
            rx_gap_clear(order);
            memset(order->gap_history, 0, sizeof(order->gap_history));
        }
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] DATA order path=%u stream=%u number=%u max=%u late=%u/%u pending=%u",
        conn->log_name, link->local_link_id, stream, number, order->highest, order->reordered, order->samples, order->pending);
    if (number <= previous || number - previous == 1) return;
    unsigned missed = number - previous - 1;
    // При редких обгонах ждём только одну дыру и только по недавно измеренному опозданию соседней DATA.
    // При частых учитываем и разброс времени доставки. DATA и RS снимают свои биты по мере прихода.
    // Следующей группе нужен свой полный срок, поэтому к уже ожидающей её не добавляем.
    unsigned grace = 0;
    int occasional = ordered && order->reordered && missed == 1;
    if ((!ordered || occasional) && !order->pending && etcp_rx_low_jitter(link, now_us)) {
        uint32_t lag = data_reorder_us(link->data_history, !ordered);
        // В запас RTO (20% RTT) должны поместиться и обгон, и задержка отправки запроса.
        if ((!ordered || lag) && lag < JITTER_JUMP_US && lag + LOSS_MARGIN_US <= link->forward_rx.ref_us/5) grace = lag + GAP_MARGIN_US;
    }
    if ((!ordered && !grace) || missed > ETCP_LINK_MAX_GAP) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] GAP suppressed path=%u stream=%u first=%u count=%u late=%u/%u limit=%u",
            conn->log_name, link->local_link_id, stream, previous + 1, missed, order->reordered, order->samples, ETCP_LINK_MAX_GAP);
        return;
    }
    unsigned requested = 0;
    for (uint32_t id = previous + 1; id < number; id++) {
        if (etcp_rs_recovered(link, ((uint64_t)stream << 32) | id)) continue;
        bitmap_set(order->gaps, id % ETCP_LINK_ORDER_WINDOW); requested++;
    }
    if (!requested) return;
    order->pending += requested;
    // После паузы даём соседней DATA хотя бы время до отложенного ACK.
    const struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    int after_gap = rx->serial == serial && rx->arrival_us && rx->last_gap_us == rx->arrival_us;
    if (ordered && order->pending == 1 && missed == 1 && after_gap && grace < ETCP_ACK_DELAY_US) grace = ETCP_ACK_DELAY_US;
    order->gap_due_us = grace ? now_us + grace : 0;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] GAP queued path=%u stream=%u first=%u count=%u late=%u/%u pending=%u grace_us=%u",
        conn->log_name, link->local_link_id, stream, previous + 1, requested, order->reordered, order->samples, order->pending,
        grace);
    etcp_conn_wake_sender(conn);
}

unsigned etcp_rx_gap_snapshot(const struct ETCP_LINK* link, uint8_t* bitmap, uint64_t* first) {
    const struct ETCP_LINK_ORDER* order = &link->rx_order;
    uint32_t start = 0;
    unsigned bytes = 0, pending = order->pending;
    memset(bitmap, 0, ETCP_GAP_BITMAP_SIZE);
    for (uint32_t id = rx_gap_first(order->highest); pending && id < order->highest; id++) {
        if (!bitmap_test(order->gaps, id % ETCP_LINK_ORDER_WINDOW)) continue;
        if (!start) start = id;
        bitmap_set(bitmap, id - start); bytes = (id - start) / 8 + 1; pending--;
    }
    *first = ((uint64_t)order->stream << 32) | start;
    return bytes;
}

struct gap_repeat {
    uint32_t first, last; // Границы оставшихся пропусков, 0 при пустом результате.
    uint8_t bitmap[ETCP_GAP_BITMAP_SIZE]; // Смещения относительно first исходного отчёта.
};

static void rx_gap_filter(const struct ETCP_LINK* link, const struct ETCP_GAP_REPORT* report, struct gap_repeat* repeat) {
    const struct ETCP_LINK_ORDER* order = &link->rx_order;
    uint32_t low = rx_gap_first(order->highest);
    for (unsigned bit = low > report->first ? low - report->first : 0; bit < report->bytes * 8u; bit++) {
        if (!bitmap_test(report->bitmap, bit)) continue;
        uint32_t number = report->first + bit;
        if (bitmap_test(order->seen, number % ETCP_LINK_SEEN_WINDOW) ||
            etcp_rs_recovered(link, ((uint64_t)order->stream << 32) | number)) continue;
        if (!repeat->first) repeat->first = number;
        repeat->last = number; bitmap_set(repeat->bitmap, bit);
    }
}

unsigned etcp_rx_gap_repeat_snapshot(const struct ETCP_LINK* link, int max_bytes, uint8_t* bitmap, uint64_t* first, uint8_t* slots) {
    const struct ETCP_LINK_ORDER* order = &link->rx_order;
    *slots = 0;
    if (!order->gap_history[0].bytes) return 0;
    struct gap_repeat repeats[ETCP_GAP_HISTORY_SIZE] = {0};
    uint32_t low = 0, high = 0;
    for (unsigned slot = 0; slot < ETCP_GAP_HISTORY_SIZE; slot++) {
        const struct ETCP_GAP_REPORT* report = &order->gap_history[slot];
        if (!report->bytes || report->sends >= ETCP_GAP_MAX_SENDS) continue;
        struct gap_repeat* repeat = &repeats[slot];
        rx_gap_filter(link, report, repeat);
        if (!repeat->first) continue;
        uint32_t next_low = !low || repeat->first < low ? repeat->first : low;
        uint32_t next_high = repeat->last > high ? repeat->last : high;
        if ((int)((next_high - next_low) / 8 + 1) > max_bytes) {
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] GAP repeat deferred by MTU path=%u first=%u sends=%u bytes=%u space=%d",
                link->etcp->log_name, link->local_link_id, repeat->first, report->sends, (next_high - next_low) / 8 + 1, max_bytes);
            continue;
        }
        low = next_low; high = next_high; *slots |= 1u << slot;
    }
    if (!*slots) return 0;
    unsigned bytes = (high - low) / 8 + 1;
    memset(bitmap, 0, bytes);
    for (unsigned slot = 0; slot < ETCP_GAP_HISTORY_SIZE; slot++) {
        if (!(*slots & (1u << slot))) continue;
        const struct ETCP_GAP_REPORT* report = &order->gap_history[slot];
        const struct gap_repeat* repeat = &repeats[slot];
        for (unsigned bit = repeat->first - report->first; bit <= repeat->last - report->first; bit++)
            if (bitmap_test(repeat->bitmap, bit)) bitmap_set(bitmap, report->first + bit - low);
    }
    *first = ((uint64_t)order->stream << 32) | low;
    return bytes;
}

static void rx_gap_commit(const struct ETCP_DGRAM* dgram) {
    struct ETCP_LINK* link = dgram->link;
    struct ETCP_LINK_ORDER* order = &link->rx_order;
    if (dgram->commit_gap) {
        unsigned offset = dgram->commit_gap;
        if (offset >= dgram->data_len || dgram->data[offset] != ETCP_SECTION_GAP ||
            !etcp_gap_section_size(dgram->data + offset, dgram->data_len - offset)) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] GAP commit invalid path=%u offset=%u len=%u",
                link->etcp->log_name, link->local_link_id, offset, dgram->data_len);
            return;
        }
        const uint8_t* data = dgram->data + offset;
        order->gap_history[1] = order->gap_history[0];
        struct ETCP_GAP_REPORT* report = &order->gap_history[0];
        report->first = 0;
        for (unsigned i = 0; i < 4; i++) report->first |= (uint32_t)data[1 + i] << (i * 8);
        report->sends = 1; report->bytes = data[9];
        memcpy(report->bitmap, data + ETCP_GAP_HEADER_SIZE, report->bytes);
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] GAP sent path=%u stream=%u first=%u count=%u send=%u/%u",
            link->etcp->log_name, link->local_link_id, order->stream, report->first, order->pending, report->sends, ETCP_GAP_MAX_SENDS);
        rx_gap_clear(order);
    }
    for (unsigned slot = 0; slot < ETCP_GAP_HISTORY_SIZE; slot++) {
        if (!(dgram->gap_repeat_mask & (1u << slot))) continue;
        struct ETCP_GAP_REPORT* report = &order->gap_history[slot];
        report->sends++;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] GAP repeated path=%u stream=%u first=%u send=%u/%u",
            link->etcp->log_name, link->local_link_id, order->stream, report->first, report->sends, ETCP_GAP_MAX_SENDS);
    }
}

/* Время до реального ACK включает и удержание ответа на пире. Не даём нескольким
 * быстрым ACK в пачке преждевременно запустить повтор. Запас убывает на 1 мс за 100 мс. */
static uint32_t udp_rto_floor(const struct ETCP_LINK* link, uint64_t now_tb) {
    uint64_t sample_tb = link->data_rtt_sample_us / 100;
    uint64_t decay = now_tb > sample_tb ? now_tb - sample_tb : 0;
    uint32_t floor = decay < link->data_rto_floor_us ? link->data_rto_floor_us - (uint32_t)decay : 0;
    return floor > 10000 ? floor : 0;
}

uint32_t etcp_tx_base_rto_us(const struct ETCP_LINK* link) {
    uint64_t rtt = link->data_rtt_us;
    if ((uint64_t)link->rtt_last * 100 > rtt) rtt = (uint64_t)link->rtt_last * 100;
    // RTT очищен от удержания ACK. При потере целой группы следующая может повторить её список.
    // Два удержания входят в запас 20% RTT. Увеличиваем его только на недостающую часть.
    uint32_t hold = link->adaptive ? link->adaptive->hold_us : 0;
    uint32_t limit = adaptive_ack_limit((uint32_t)rtt, 0);
    if (hold > limit) hold = limit;
    uint64_t reserve = 10ULL * hold > rtt ? 20ULL * hold : 2 * rtt; // Десятые доли мкс, округляем вверх только итог.
    uint64_t rto = rtt ? rtt + (reserve + 15ULL * link->data_jitter_us + 9) / 10 + 3000 : 1000000;
    if (rto < 10000) rto = 10000;
    if (rto < link->data_rto_floor_us) {
        uint32_t floor = udp_rto_floor(link, get_time_tb());
        if (floor > rto) rto = floor;
    }
    if (10ULL * hold > rtt)
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] RTO grouped ACK RTT_us=%llu hold_us=%u limit_us=%u reserve_us=%u jitter_us=%u RTO_us=%llu",
            link->local_link_id, (unsigned long long)rtt, hold, limit, 2 * hold, link->data_jitter_us, (unsigned long long)rto);
    /* RTO должен покрывать измеренный RTT: потолок 1s вызывал повторы ещё стоящих в BLE-очереди кадров. */
    if (rto > UINT32_MAX) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "RTO saturated link=%u DATA_RTT_us=%u KA_RTT_us=%llu jitter_us=%u computed_us=%llu",
            link->local_link_id, link->data_rtt_us, (unsigned long long)link->rtt_last * 100,
            link->data_jitter_us, (unsigned long long)rto);
        rto = UINT32_MAX;
    }
    return (uint32_t)rto;
}

/* Молчание ограничивает только частоту повторов DATA. Оценку времени оборота пути сохраняем. */
uint32_t etcp_tx_rto_us(const struct ETCP_LINK* link) {
    uint32_t rto = etcp_tx_base_rto_us(link);
    if (link->adaptive && link->adaptive->rto_backoff_us > rto) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] DATA silence RTO base_us=%u floor_us=%u",
            link->local_link_id, rto, link->adaptive->rto_backoff_us);
        rto = link->adaptive->rto_backoff_us;
    }
    return rto;
}

/* Временная занятость UP-пути не отменяет резерв: учитываем согласование и статус, а не pacing/кредит драйвера. */
static uint32_t single_path_rto_min(const struct ETCP_LINK* link) {
    if (!link->single_path_rto_min_us || !link->initialized || !link->link_status || link->closing) return 0;
    for (const struct ETCP_LINK* other = link->etcp->links; other; other = other->next)
        if (other != link && other->initialized && other->link_status && !other->closing) return 0;
    return link->single_path_rto_min_us;
}

static uint32_t attempt_rto_us(const struct ETCP_TX_ATTEMPT* attempt, uint32_t base, uint32_t minimum) {
    uint64_t floor = (uint64_t)minimum * (attempt->is_retry ? 2 : 1);
    return floor > UINT32_MAX ? UINT32_MAX : floor > base ? (uint32_t)floor : base;
}

// Если вслед за первым RTO вот-вот истекут ещё два, проверим их вместе. До этого ACK и GAP
// по-прежнему работают с живыми попытками. Для последней DATA и повторов ничего не откладываем.
static uint64_t grouped_rto_deadline(const struct ETCP_LINK* link, uint32_t rto, uint64_t now) {
    const struct adaptive_path* u = link->adaptive;
    if (!u || u->policy != ADAPTIVE_LATENCY || !u->answer_us || !u->gap_us || link->data_rto_streak ||
        link->queued_retries || link->inflight_packets < ETCP_TX_STALL_THRESHOLD) return 0;
    if (now < u->answer_us + u->gap_us + 2ULL*u->jitter_us) return 0;

    const struct ETCP_TX_ATTEMPT* first = (const struct ETCP_TX_ATTEMPT*)link->attempts->head;
    if (!first || u->order.highest >= first->link_serial) return 0;
    const struct ETCP_TX_ATTEMPT* last = first;
    for (unsigned i = 0; i < ETCP_TX_STALL_THRESHOLD; i++) {
        if (i) last = (const struct ETCP_TX_ATTEMPT*)last->ll.next;
        if (!last || !last->sent_at_us || last->is_retry || !logical_find(link->etcp, last->seq)) return 0;
    }
    uint64_t due = last->sent_at_us + rto;
    uint32_t limit = rto/8 < 20000 ? rto/8 : 20000;
    if (due <= now || due > first->sent_at_us + rto + limit) return 0;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Group DATA timers seq=%u..%u silence_us=%llu wait_us=%llu RTO_us=%u",
        link->local_link_id, first->seq, last->seq, (unsigned long long)(now-u->answer_us), (unsigned long long)(due-now), rto);
    return due;
}

/* При разных сроках голова FIFO не обязательно истекает первой. Обычный путь сохраняет проверку одной головы. */
void etcp_tx_update_rto(struct ETCP_LINK* link) {
    if (!link->attempts || link->etcp->close_requested || link->etcp->state == 2) return;
    uint32_t base = etcp_tx_rto_us(link), minimum = single_path_rto_min(link);
    int changed = !!minimum != link->single_path_rto_active;
    if (changed) {
        link->single_path_rto_active = !!minimum;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] DATA RTO policy link=%u single_path=%d first_min_us=%u retry_min_us=%llu base_us=%u",
            link->etcp->log_name, link->local_link_id, !!minimum, minimum, (unsigned long long)minimum * 2, base);
    }
    uint64_t deadline = link->retry_due_us;
    if (link->path_check.due_us && (!deadline || link->path_check.due_us < deadline))
        deadline = link->path_check.due_us;
    for (struct ll_entry* e = link->attempts->head; e; e = e->next) {
        struct ETCP_TX_ATTEMPT* attempt = (struct ETCP_TX_ATTEMPT*)e;
        if (!attempt->sent_at_us) continue;
        uint64_t due = attempt->sent_at_us + attempt_rto_us(attempt, base, minimum);
        if (!deadline || due < deadline) deadline = due;
        if (!minimum) break;
    }
    if (!deadline) {
        if (link->retrans_timer) {
            uasync_cancel_timeout(link->etcp->instance->ua, link->retrans_timer); link->retrans_timer = NULL;
        }
        link->retrans_deadline_us = 0;
        return;
    }
    if (!changed && link->retrans_timer && link->retrans_deadline_us <= deadline) return;
    uint64_t now = get_time_us();
    if (!minimum && !link->retry_due_us && deadline <= now) {
        uint64_t nearby = grouped_rto_deadline(link, base, now);
        if (!changed && link->retrans_timer && link->retrans_deadline_us <= nearby) return;
        if (nearby) deadline = nearby;
    }
    if (link->retrans_timer) {
        uasync_cancel_timeout(link->etcp->instance->ua, link->retrans_timer); link->retrans_timer = NULL;
    }
    uint64_t delay = deadline > now ? 1 + (deadline - now - 1) / 100 : 0;
    if (delay > INT_MAX) delay = INT_MAX;
    link->retrans_deadline_us = deadline;
    link->retrans_timer = uasync_set_timeout(link->etcp->instance->ua, (int)delay, link, retransmit_cb, "etcp_attempt_rto");
    if (!link->retrans_timer) {
        struct ETCP_CONN* conn = link->etcp;
        link->retrans_deadline_us = 0;
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot schedule DATA timer link=%u delay_tb=%llu attempts=%u retry_due_us=%llu",
            conn->log_name, link->local_link_id, (unsigned long long)delay, link->inflight_packets, (unsigned long long)link->retry_due_us);
        conn->callbacks_running++; etcp_connection_close(conn); conn->callbacks_running--;
    } else {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] DATA timer link=%u delay_tb=%llu deadline_us=%llu RTO_us=%u retry_due_us=%llu",
            link->etcp->log_name,link->local_link_id,(unsigned long long)delay,
            (unsigned long long)deadline,base,(unsigned long long)link->retry_due_us);
    }
}

/* Ожидание принадлежит пути. Повторный просмотр очереди не отодвигает уже назначенное пробуждение. */
void etcp_tx_defer_retries(struct ETCP_LINK* link, uint64_t until_us) {
    if (link->closing || link->etcp->close_requested || link->etcp->state == 2) return;
    if (!link->queued_retries || !link->initialized || !link->link_status || until_us <= get_time_us()) until_us = 0;
    if (link->retry_due_us == until_us || (link->retry_due_us && link->retry_due_us < until_us)) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] retry %s path=%u queued=%u attempts=%u old_due_us=%llu due_us=%llu",
        link->etcp->log_name, until_us ? "deferred" : "released", link->local_link_id, link->queued_retries,
        link->inflight_packets, (unsigned long long)link->retry_due_us, (unsigned long long)until_us);
    link->retry_due_us = until_us;
    etcp_tx_update_rto(link);
    if (!until_us && link->queued_retries) etcp_conn_wake_sender(link->etcp);
}

/* ACK старой попытки и успешная отправка через любой путь одинаково снимают долг из очереди повторов. */
void etcp_tx_remove_ready(struct ETCP_CONN* conn, struct INFLIGHT_PACKET* packet) {
    struct ETCP_LINK* link = packet->last_link;
    queue_remove_data(conn->input_send_q, &packet->ll);
    if (!link) return;
    if (!link->queued_retries) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] retry accounting mismatch path=%u seq=%u", conn->log_name, link->local_link_id, packet->seq);
        abort();
    }
    if (!--link->queued_retries) {
        link->retry_probe = 0;
        if (link->retry_due_us) etcp_tx_defer_retries(link, 0);
    }
}

void etcp_tx_conn_update_rto(struct ETCP_CONN* conn) {
    for (struct ETCP_LINK* link = conn->links; link && !conn->close_requested; link = link->next)
        if (link->single_path_rto_min_us) etcp_tx_update_rto(link);
}

/* Долгая очередь может скрыть от нас весь рост RTT. Ждём дольше только если после отправки
 * не подтверждена ни одна попытка. Для следующего шага должна истечь уже новая отправка. */
static void extend_silent_rto(struct ETCP_LINK* link, const struct ETCP_TX_ATTEMPT* attempt) {
    struct adaptive_path* u = link->adaptive;
    if (!u || attempt->link_serial <= u->rto_through) return;
    if (u->progress_us >= attempt->sent_at_us || u->repeat_ack_us >= attempt->sent_at_us) return;
    const uint32_t limit_us = 3000000;
    uint32_t prior = etcp_tx_rto_us(link);
    if (prior >= limit_us) return;
    u->rto_backoff_us = prior > limit_us / 4 ? limit_us : 4 * prior;
    u->rto_through = link->tx_link_serial;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] DATA silence seq=%u serial=%llu through=%llu RTO_us=%u->%u",
        link->local_link_id, attempt->seq, (unsigned long long)attempt->link_serial,
        (unsigned long long)u->rto_through, prior, u->rto_backoff_us);
}

/* Признак жизни снимает только добавочный срок. Старые отправки не должны тут же вернуть его. */
static int clear_silent_rto(struct ETCP_LINK* link, const char* reason) {
    struct adaptive_path* u = link->adaptive;
    if (!u || !u->rto_backoff_us) return 0;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] DATA silence ended by %s, clear RTO floor_us=%u through=%llu",
        link->local_link_id, reason, u->rto_backoff_us, (unsigned long long)link->tx_link_serial);
    u->rto_through = link->tx_link_serial;
    u->rto_backoff_us = 0;
    return 1;
}

// Временная занятость шейпера не отменяет резерв. У кандидата должно быть место для
// целой DATA хотя бы при пустом окне. Проверяем только при подозрении на потерю пути.
static int other_path(const struct ETCP_LINK* link, unsigned len, int require_healthy) {
    for (const struct ETCP_LINK* l = link->etcp->links; l; l = l->next) {
        if (l == link || l->closing || l->policy_retiring || !l->initialized || !l->link_status ||
            (require_healthy && (l->tx_stalled || l->path_check.since_us)) || !etcp_link_data_fits(l, len)) continue;
        if (l->inflight_lim_bytes >= len || l->inflight_packets) return 1;
    }
    return 0;
}

int etcp_tx_path_backup(const struct ETCP_LINK* link, unsigned len) {
    return other_path(link, len, 1);
}

static void begin_path_check(struct ETCP_LINK* link) {
    link->path_check = (struct etcp_path_check){.since_us=get_time_us(), .through=link->tx_link_serial};
    // Дополнительное ожидание нужно на единственном пути. С резервом сохраняем исходный
    // срок спасения уже летящих фрагментов, включая DATA, отправленные до третьего RTO.
    clear_silent_rto(link, "alternate DATA path");
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] checking DATA path=%u after %u RTO, multipath flight=%u",
        link->etcp->log_name, link->local_link_id, link->data_rto_streak, link->inflight_packets);
}

void etcp_tx_cancel_check(struct ETCP_LINK* link) {
    link->path_echo = 0;
    link->data_ack_us = 0;
    if (!link->path_check.since_us) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] cancel path check link=%u", link->etcp->log_name, link->local_link_id);
    link->path_check = (struct etcp_path_check){0};
    etcp_tx_update_rto(link);
}

void etcp_tx_prepare_check(struct ETCP_LINK* link, unsigned len) {
    if (!link->adaptive || link->data_rto_streak < ETCP_TX_STALL_THRESHOLD || !link->initialized ||
        !link->link_status || link->closing || link->policy_retiring || !other_path(link, len, 0)) return;
    if (!link->path_check.since_us) begin_path_check(link);
}

static void path_check_sent(struct ETCP_LINK* link, uint64_t id) {
    struct etcp_path_check* p = &link->path_check;
    if (!p->since_us) return;
    uint32_t interval = p->full_size && p->misses ? 400000 : 200000;
    uint32_t rto = etcp_tx_base_rto_us(link);
    p->id = id;
    p->due_us = get_time_us() + (interval > rto ? interval : rto);
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] path check sent link=%u id=%llu size=%u misses=%u wait_us=%u",
        link->etcp->log_name, link->local_link_id, (unsigned long long)id, p->full_size, p->misses, interval > rto ? interval : rto);
    etcp_tx_update_rto(link);
}

void etcp_tx_path_echo(struct ETCP_LINK* link, uint64_t id) {
    struct etcp_path_check* p = &link->path_check;
    if (!id || id != p->id || get_time_us() >= p->due_us) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] stale path echo link=%u id=%llu waiting=%llu",
            link->etcp->log_name, link->local_link_id, (unsigned long long)id, (unsigned long long)p->id);
        return;
    }
    p->id = 0;
    p->granted = 1;
    p->misses = 0;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] path echo link=%u id=%llu, allow one DATA",
        link->etcp->log_name, link->local_link_id, (unsigned long long)id);
    etcp_conn_wake_sender(link->etcp);
}

// Три соседние DATA могут истечь одновременно. Только независимые неотвеченные
// проверки подтверждают длительное молчание при наличии рабочего резервного пути.
static void path_check_expired(struct ETCP_LINK* link, uint64_t now) {
    struct etcp_path_check* p = &link->path_check;
    // В интервал 0..500 мс попадают три отправки с шагом 200 мс. Четвёртая
    // обязательно проверяет путь уже после такой паузы, даже если пакеты были отброшены.
    // В маленьком окне серия потерь захватывает сами запросы. До первого эха
    // учитываем также число потерянных DATA. Успешное эхо разделяет серии:
    // последующую недоступность больших пакетов проверяем отдельно.
    enum { MISSED_CHECKS = 4, SHORT_BURST = 12 };
    if (p->id && p->misses < UINT8_MAX) p->misses++;
    int short_burst = !p->full_size && link->data_rto_streak + p->misses <= SHORT_BURST;
    if (p->id && p->misses >= MISSED_CHECKS && !link->tx_stalled && !short_burst) {
        link->tx_stalled = 1;
        link->tx_stalled_since_us = now;
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] DATA path stalled link=%u data_RTO=%u missed_checks=%u size=%u elapsed_us=%llu",
            link->etcp->log_name, link->local_link_id, link->data_rto_streak, p->misses, p->full_size,
            (unsigned long long)(now - p->since_us));
    }
    p->id = p->due_us = p->granted = 0;
}

enum attempt_loss { ATTEMPT_NO_LOSS, ATTEMPT_RTO, ATTEMPT_RTO_UNOBSERVED, ATTEMPT_GAP, ATTEMPT_RS };

/* Снять физическую запись. Возврат 1, если логический payload ещё ждал ACK. */
static int attempt_retire(struct ETCP_LINK* link, struct ETCP_TX_ATTEMPT* attempt, enum attempt_loss loss, int retry) {
    struct ETCP_CONN* conn = link->etcp;
    struct INFLIGHT_PACKET* packet = logical_find(conn, attempt->seq);
    int logical_pending = packet != NULL;
    if (!conn->active_attempts || link->inflight_bytes < attempt->ll.len || !link->inflight_packets ||
        (packet && !packet->active_attempts)) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] attempt accounting mismatch link=%u key=%llu seq=%u flight=%u/%u len=%u logical=%u",
            conn->log_name, link->local_link_id, (unsigned long long)attempt->attempt_id, attempt->seq,
            link->inflight_bytes, link->inflight_packets, attempt->ll.len, packet ? packet->active_attempts : 0);
        abort();
    }
    link->inflight_bytes -= attempt->ll.len; link->inflight_packets--; conn->active_attempts--;
    if (packet) packet->active_attempts--;
    struct etcp_path_check* check = &link->path_check;
    if (check->trial && check->trial == attempt->link_serial) {
        check->trial = 0;
        if (loss == ATTEMPT_RTO || loss == ATTEMPT_GAP) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] path=%u echo succeeded but trial DATA seq=%u expired, probe size=%u",
                conn->log_name, link->local_link_id, attempt->seq, check->full_size);
        }
    }
    if (loss == ATTEMPT_RTO) {
        conn->diagnostic_rtos++;
        if (!packet) {
            conn->diagnostic_rto_acked++;
            conn->diagnostic_rto_acked_bytes += attempt->ll.len;
            /* Логический ACK не доказывает доставку этой попытки, а отсутствие её ACK не доказывает потерю. */
            loss = ATTEMPT_RTO_UNOBSERVED; retry = 0;
        }
        if (conn->diagnostic_on_rto) conn->diagnostic_on_rto(conn, attempt->seq, (uint16_t)attempt->attempt_id, !packet);
        if (loss == ATTEMPT_RTO) {
            if (link->data_rto_streak < ETCP_TX_STALL_THRESHOLD || (check->since_us && link->data_rto_streak < UINT8_MAX))
                link->data_rto_streak++;
            if (link->adaptive && link->data_rto_streak >= ETCP_TX_STALL_THRESHOLD && other_path(link, attempt->ll.len, 0)) {
                if (!check->since_us) begin_path_check(link);
            } else if (!link->tx_stalled && link->data_rto_streak >= ETCP_TX_STALL_THRESHOLD) {
                link->tx_stalled = 1; link->tx_stalled_since_us = get_time_us();
                DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] DATA path stalled link=%u consecutive_RTO=%u seq=%u flight=%u",
                    conn->log_name, link->local_link_id, link->data_rto_streak, attempt->seq, link->inflight_bytes);
            }
            if (link->tx_stalled && !check->since_us) extend_silent_rto(link, attempt);
        }
    } else if (loss == ATTEMPT_GAP) conn->diagnostic_fast_losses++;
    if (loss != ATTEMPT_NO_LOSS && loss != ATTEMPT_RTO_UNOBSERVED && link->bbr) {
        if (loss == ATTEMPT_RTO) link->timeline.loss_rto++;
        else if (loss == ATTEMPT_GAP) link->timeline.loss_gap++;
        else link->timeline.loss_rs++;
        uint64_t lost = (uint64_t)link->bbr_lost_bytes_since_ack + attempt->ll.len;
        link->bbr_lost_bytes_since_ack = lost > INT_MAX ? INT_MAX : (uint32_t)lost;
        unsigned source = loss == ATTEMPT_RTO ? BBR_LOSS_RTO : loss == ATTEMPT_GAP ? BBR_LOSS_GAP : BBR_LOSS_RS;
        link->bbr_loss_sources |= source;
        link->tx_report.lost_bytes += attempt->ll.len;
        link->tx_report.loss_sources |= source;
        bbr_note_loss(link->bbr);
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] retire link=%u attempt=%u seq=%u reason=%s flight=%u/%u logical_pending=%u logical_active=%u",
        conn->log_name, link->local_link_id, (unsigned)(uint16_t)attempt->attempt_id, attempt->seq,
        loss == ATTEMPT_GAP ? "GAP" : loss == ATTEMPT_RTO ? "RTO" : loss == ATTEMPT_RTO_UNOBSERVED ? "RTO/logical-ACK" :
        loss == ATTEMPT_RS ? "RS" : retry ? "link_close/TX error" : "ACK/rollback",
        link->inflight_bytes, link->inflight_packets,
        !!packet, packet ? packet->active_attempts : 0);
    repeat_index_remove(link, attempt);
    queue_remove_data(link->attempts, &attempt->ll); queue_entry_free(&attempt->ll);
    if (retry && packet && !packet->active_attempts && packet->state == INFLIGHT_STATE_WAIT_ACK && !conn->close_requested) {
        queue_remove_data(conn->input_wait_ack, &packet->ll);
        packet->state = INFLIGHT_STATE_WAIT_SEND;
        if (packet->retrans_req_count != UINT32_MAX) packet->retrans_req_count++;
        if (queue_data_put_with_index(conn->input_send_q, &packet->ll) < 0) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] failed to queue retry after retiring attempt", conn->log_name);
            conn->callbacks_running++; etcp_connection_close(conn); conn->callbacks_running--;
        } else if (packet->last_link) packet->last_link->queued_retries++;
        conn->retransmissions_count++;
        etcp_conn_wake_sender(conn);
    }
    return logical_pending;
}

static void attempt_ack_progress(struct ETCP_LINK* link, const struct ETCP_TX_ATTEMPT* attempt) {
    link->data_ack_us = get_time_us();
    if (link->path_check.since_us) {
        if (attempt->link_serial <= link->path_check.through || attempt->sent_at_us < link->tx_stalled_since_us) return;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] DATA path verified link=%u seq=%u elapsed_us=%llu",
            link->etcp->log_name, link->local_link_id, attempt->seq,
            (unsigned long long)(link->data_ack_us - link->path_check.since_us));
        link->path_check = (struct etcp_path_check){0};
    }
    clear_silent_rto(link, "DATA ACK");
    if (link->tx_stalled && attempt->sent_at_us < link->tx_stalled_since_us) return;
    if (link->tx_stalled) DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[%s] DATA path recovered link=%u seq=%u attempt=%u",
        link->etcp->log_name, link->local_link_id, attempt->seq, (unsigned)(uint16_t)attempt->attempt_id);
    link->data_rto_streak = link->tx_stalled = 0; link->tx_stalled_since_us = 0;
}

unsigned etcp_ack_repeat_apply(struct ETCP_LINK* link, const uint8_t* data, unsigned len) {
    uint64_t mask[REPEAT_WORDS];
    unsigned size = repeat_decode(data, len, mask);
    if (!size) return 0;
    struct ETCP_CONN* conn = link->etcp;
    uint64_t first = repeat_read(data + 1, 8), last = first + repeat_read(data + 9, 2) - 1;
    if (!etcp_ack_repeat_supported(link) || first >> 32 != link->tx_link_serial >> 32) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT stale/foreign path=%u range=%llu..%llu last_sent=%llu supported=%d",
            conn->log_name, link->local_link_id, (unsigned long long)first, (unsigned long long)last,
            (unsigned long long)link->tx_link_serial, etcp_ack_repeat_supported(link));
        return size;
    }
    if (last > link->tx_link_serial) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT beyond TX path=%u last=%llu last_sent=%llu",
            conn->log_name, link->local_link_id, (unsigned long long)last, (unsigned long long)link->tx_link_serial);
        return size;
    }
    struct ETCP_ACK_REPEAT_TX* tx = link->ack_repeat_tx;
    if (!tx) return size;
    /* Совместить маску провода с занятостью кольца, в том числе на переходе через его конец. */
    unsigned offset = (unsigned)first & (tx->size - 1), shift = offset % 64, words = tx->size / 64;
    unsigned retired = 0, bytes = 0;
    for (unsigned i = 0; i < REPEAT_WORDS && !conn->close_requested && !conn->reinit_pending; i++) {
        if (!mask[i]) continue;
        unsigned word = (offset / 64 + i) & (words - 1);
        uint64_t occupied = tx->occupied[word] >> shift;
        if (shift) occupied |= tx->occupied[(word + 1) & (words - 1)] << (64 - shift);
        for (uint64_t bits = mask[i] & occupied; bits && !conn->close_requested && !conn->reinit_pending; bits &= bits - 1) {
            unsigned delta = i * 64 + (unsigned)__builtin_ctzll(bits);
            struct ETCP_TX_ATTEMPT* attempt = tx->slot[(offset + delta) & (tx->size - 1)];
            if (!attempt || attempt->link_serial != first + delta) continue;
            uint32_t seq = attempt->seq;
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT matched path=%u seq=%u attempt=%u serial=%llu",
                conn->log_name, link->local_link_id, seq, (unsigned)(uint16_t)attempt->attempt_id, (unsigned long long)attempt->link_serial);
            attempt_ack_progress(link, attempt); bytes += attempt->ll.len; retired++;
            if (attempt_retire(link, attempt, ATTEMPT_NO_LOSS, 0)) etcp_ack_recv(conn, seq);
        }
    }
    if (retired) {
        if (link->adaptive) {
            link->adaptive->repeat_ack_us = get_time_us();
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] ACK_REPEAT closed %u DATA before exact ACK, bytes=%llu",
                link->local_link_id, retired, (unsigned long long)bytes);
        }
        /* Прежнее время ACK не переносим в модель и не сбрасываем накопленные сигналы потерь. */
        conn->diagnostic_ack_repeat_acks += retired; conn->diagnostic_ack_repeat_acked_bytes += bytes;
        link->acked_bytes += bytes; link->acked_packets += retired;
        if (!conn->close_requested && !conn->reinit_pending) { etcp_tx_update_rto(link); etcp_conn_wake_sender(conn); }
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] ACK_REPEAT applied path=%u first=%llu last=%llu retired=%u bytes=%u",
        conn->log_name, link->local_link_id, (unsigned long long)first, (unsigned long long)last, retired, bytes);
    return size;
}

void etcp_tx_failed(struct ETCP_LINK* link, uint64_t attempt_id, int error) {
    if (!link || link->closing || !link->attempts || !attempt_id) return;
    struct ETCP_TX_ATTEMPT* attempt = (struct ETCP_TX_ATTEMPT*)queue_find_data_by_index(link->attempts, &attempt_id);
    if (!attempt || !attempt->sent_at_us) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "stale local TX error: attempt=%llu error=%d", (unsigned long long)attempt_id, error); return;
    }
    DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] local TX failed: path=%u attempt=%llu error=%d; scheduling retry",
        link->etcp->log_name, link->local_link_id, (unsigned long long)attempt_id, error);
    attempt_retire(link, attempt, ATTEMPT_NO_LOSS, 1);
    etcp_tx_update_rto(link);
}

void etcp_tx_gap(struct ETCP_LINK* link, uint64_t first, const uint8_t* bitmap, unsigned bytes) {
    struct ETCP_CONN* conn = link->etcp;
    uint32_t first_number = (uint32_t)first, last_number = (uint32_t)link->tx_link_serial;
    if (first >> 32 != link->tx_link_serial >> 32) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] GAP stale/foreign path=%u first=%llu last_sent=%llu",
            conn->log_name, link->local_link_id, (unsigned long long)first, (unsigned long long)link->tx_link_serial);
        return;
    }
    if (!first_number || first_number >= last_number || !bytes || bytes > ETCP_GAP_BITMAP_SIZE || !(bitmap[0] & 1) || !bitmap[bytes - 1]) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid GAP path=%u first=%llu last_sent=%llu bytes=%u",
            conn->log_name, link->local_link_id, (unsigned long long)first, (unsigned long long)link->tx_link_serial, bytes);
        return;
    }
    unsigned span = 0, run = 0;
    for (unsigned i = 0; i < bytes * 8; i++) {
        if (!bitmap_test(bitmap, i)) { run = 0; continue; }
        if (++run > ETCP_LINK_MAX_GAP || i >= last_number - first_number) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid GAP range path=%u first=%llu offset=%u run=%u last=%u",
                conn->log_name, link->local_link_id, (unsigned long long)first, i, run, last_number);
            return;
        }
        span = i + 1;
    }
    uint64_t last = first + span - 1;
    unsigned retired = 0;
    for (struct ll_entry* entry = link->attempts->head; entry && !conn->close_requested;) {
        struct ETCP_TX_ATTEMPT* attempt = (struct ETCP_TX_ATTEMPT*)entry;
        entry = entry->next;
        if (attempt->link_serial < first) continue;
        if (attempt->link_serial > last) break;
        if (!bitmap_test(bitmap, (unsigned)(attempt->link_serial - first)) || !attempt->sent_at_us || !logical_find(conn, attempt->seq))
            continue;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] fast loss path=%u serial=%llu seq=%u attempt=%u",
            conn->log_name, link->local_link_id, (unsigned long long)attempt->link_serial, attempt->seq, (uint16_t)attempt->attempt_id);
        attempt_retire(link, attempt, ATTEMPT_GAP, 1); retired++;
    }
    if (retired) etcp_tx_update_rto(link);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] GAP applied path=%u first=%llu span=%u retired=%u",
        conn->log_name, link->local_link_id, (unsigned long long)first, span, retired);
}

static void retransmit_cb(void* arg) {
    struct ETCP_LINK* link = arg;
    link->retrans_timer = NULL;
    link->retrans_deadline_us = 0;
    uint64_t now = get_time_us();
    int check_due = link->path_check.due_us && now >= link->path_check.due_us;
    if (check_due) path_check_expired(link, now);
    int retry_due = link->retry_due_us && now >= link->retry_due_us;
    if (retry_due) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] retry ready path=%u queued=%u late_us=%llu attempts=%u",
            link->etcp->log_name, link->local_link_id, link->queued_retries, (unsigned long long)(now-link->retry_due_us), link->inflight_packets);
        link->retry_due_us = 0;
    }
    uint32_t base = etcp_tx_rto_us(link), minimum = single_path_rto_min(link);
    struct ll_entry* e = link->attempts->head;
    unsigned expired = 0;
    while (e) {
        uasync_realtime_checkpoint();
        struct ETCP_TX_ATTEMPT* attempt = (struct ETCP_TX_ATTEMPT*)e;
        e = e->next;
        if (!attempt->sent_at_us) continue;
        uint32_t rto = attempt_rto_us(attempt, base, minimum);
        if (now - attempt->sent_at_us < rto) { if (!minimum) break; else continue; }
        if (!expired && !minimum && grouped_rto_deadline(link, base, now)) break;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] RTO link=%u attempt=%u seq=%u age_us=%llu RTO_us=%u base_us=%u "
            "single_path=%d retry=%u DATA_RTT_us=%u KA_RTT_us=%u jitter_us=%u feedback_floor_us=%u",
            link->etcp->log_name, link->local_link_id, (unsigned)(uint16_t)attempt->attempt_id, attempt->seq,
            (unsigned long long)(now - attempt->sent_at_us), rto, base, !!minimum, attempt->is_retry,
            link->data_rtt_us, link->rtt_last * 100, link->data_jitter_us, udp_rto_floor(link, now / 100));
        attempt_retire(link, attempt, ATTEMPT_RTO, 1);
        expired++;
    }
    etcp_tx_update_rto(link);
    if (expired || retry_due || check_due) etcp_conn_wake_sender(link->etcp);
}

int etcp_tx_link_init(struct ETCP_LINK* link) {
    link->rx_payload_bytes = link->rx_data_bytes = link->rx_data_time_us = 0;
    link->rx_parity_bytes = link->rx_parity_time_us = 0;
    link->rx_feedback_bytes = link->rx_feedback_at_point = 0;
    link->peer_rx_paced_bytes = link->peer_rx_paced_time_us = 0;
    link->window_rx = (struct ETCP_WINDOW_RX_POINT){0};
    memset(&link->ack_timing, 0, sizeof(link->ack_timing));
    link->attempts = queue_new(link->etcp->instance->ua, 128, 0, 8, "ETCP attempts");
    link->ack_q = queue_new(link->etcp->instance->ua, 128, 0, 8, "ETCP path ACK");
    if (link->attempts && link->ack_q && (!link->bbr || !etcp_forward_udp(link) || !adaptive_init(link))) {
        queue_set_size_limit(link->attempts, MAX_INFLIGHT_SIZE);
        queue_set_size_limit(link->ack_q, MAX_INFLIGHT_SIZE);
        return 0;
    }
    DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot initialize TX queues or UDP controller", link->etcp->log_name);
    if (link->attempts) queue_free(link->attempts);
    if (link->ack_q) queue_free(link->ack_q);
    link->attempts = link->ack_q = NULL;
    return -1;
}

/* Применить расчётную пару одной дорожкой при bootstrap, ACK и откате без ACK. */
static void etcp_bbr_apply_limits(struct ETCP_LINK* link, uint32_t cwnd, uint32_t pacing) {
    if (link->adaptive) {
        // У нового регулятора одно окно DATA. Шейпер может работать и ниже 500 кбит/с.
        uint32_t mss = link->etcp->normalizer->frag_size;
        if (cwnd < mss) cwnd = mss;
        if (cwnd > link->etcp->max_inflight) cwnd = link->etcp->max_inflight;
        link->bbr_nominal_cwnd = link->bbr_model_cwnd = cwnd;
        link->bbr_model_pacing = pacing;
    } else if (etcp_forward_udp(link)) {
        uint32_t cap = link->etcp->max_inflight;
        uint32_t mss = link->etcp->normalizer->frag_size;
        if (cwnd > cap) cwnd = cap;
        struct bbr_udp_tx_limits limits = bbr_udp_tx_limits(link->bbr, cwnd, pacing, mss, cap);
        unsigned old_flags = (link->bbr_nominal_cwnd > link->bbr_model_cwnd) |
            (link->bbr_pacing_rate > link->bbr_model_pacing) << 1 | (link->inflight_lim_bytes < link->bbr_nominal_cwnd) << 2;
        unsigned flags = (limits.cwnd > cwnd) | (limits.pacing > pacing) << 1 | (limits.flight_limit_bytes < limits.cwnd) << 2;
        if (flags != old_flags)
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] BBR DATA limits path=%u phase=%s model_cwnd=%u nominal_cwnd=%u "
                "flight_B=%u flight_limit_bytes=%u model_pacing_Bps=%u pacing_Bps=%u",
                link->etcp->log_name, link->local_link_id, bbr_diag_phase_name(bbr_diagnostic_phase(link->bbr)),
                cwnd, limits.cwnd, link->inflight_bytes, limits.flight_limit_bytes, pacing, limits.pacing);
        link->bbr_model_cwnd = cwnd; link->bbr_model_pacing = pacing; link->bbr_nominal_cwnd = limits.cwnd;
        cwnd = limits.flight_limit_bytes; pacing = limits.pacing;
    }
    etcp_link_update_inflight_lim(link, cwnd);
    etcp_loadbalancer_set_pacing_rate(link, pacing);
}

static const char* bbr_metric_number(char buf[21], uint64_t value, const char* fallback) {
    if (fallback) return fallback;
    snprintf(buf, 21, "%llu", (unsigned long long)value);
    return buf;
}

#define BBR_TEXT(value, fallback) bbr_metric_number((char[21]){0}, (value), (fallback))
#define BBR_BOUND(value) BBR_TEXT((value), (value) == UINT32_MAX ? "unbounded" : NULL)
#define BBR_MEASURED(value) BBR_TEXT((value), (value) ? NULL : "n/a")
#define BBR_RTT(value) BBR_TEXT((value), !(value) || (value) == UINT32_MAX ? "n/a" : NULL)

/* Монитор читает готовые решения без пересчёта истории и без изменения счётчиков.
 * RX характеризует приход DATA от пира, TX — локальную отправку и обратную связь по ACK. */
int etcp_udp_append_monitor(struct strbuf* text, const struct ETCP_LINK* link, uint64_t now_us) {
    if (!etcp_forward_udp(link)) return 0;
    const struct ETCP_DATA_HISTORY* h = link->data_history;
    const struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    const struct ETCP_LOSS_RX* loss = link->loss_rx;
    const struct bbr* bbr = link->bbr;
    if (h && h->profile_samples) {
        int fresh = data_history_fresh(h, (uint64_t)link->rx_order.stream << 32, now_us);
        if (strbuf_addf(text,
            "  UDP RX relTT shape=%s profile=%s age_ms=%s p90_p10_us=%u rel_tt_noise_us=%u reorder_us=%u\n"
            "    samples=%u pairs=%u jumps_up=%u jumps_down=%u gap_ms=%u crossings=%u reordered=%u/%u\n",
            jitter_names[h->shape], fresh ? "fresh" : "stale",
            BBR_TEXT((now_us - h->profile_us) / 1000, now_us < h->profile_us ? "n/a" : NULL),
            h->spread_us, data_history_noise(link, (uint64_t)link->rx_order.stream << 32, now_us), fresh ? h->reorder_us : 0,
            h->profile_samples, h->profile_pairs, h->jumps_up, h->jumps_down, h->gap_ms, h->crossings, link->rx_order.reordered, link->rx_order.samples) < 0) goto failed;
    } else if (strbuf_addf(text, "  UDP RX relTT shape=unknown profile=%s samples=%u\n",
            link->data_history_unavailable ? "unavailable" : h ? "collecting" : "no-data", h ? h->profile_pending : 0) < 0) goto failed;
    if (rx->last_samples) {
        unsigned marks = etcp_forward_marks(link, now_us);
        if (strbuf_addf(text,
            "  RX forward valid=%s queue=%u drained=%u loss=%u noisy=%u extra_us=%u jitter_us=%u warn_us=%u clear_us=%u\n"
            "    last_window_us=%u period_us=%u samples=%u extended=%s extending_now=%s\n",
            marks & BBR_FWD_VALID ? "yes" : "no", !!(marks & BBR_FWD_QUEUE), !!(marks & BBR_FWD_DRAINED),
            !!(marks & BBR_FWD_LOSS), !!(marks & BBR_FWD_NOISY), rx->delay_us, rx->jitter_us, rx->threshold_us, rx->clear_us,
            rx->last_window_us, rx->last_period_us, rx->last_samples, rx->last_extended ? "yes" : "no",
            rx->extending ? "yes" : "no") < 0) goto failed;
    }
    if (loss && loss->last_end && strbuf_addf(text,
            "  RX LOSS_REPORT last_end=%u base_cutoff_us=%u cutoff_us=%u missing=%u late=%u\n",
            loss->last_end, loss->last_base_us, loss->last_cutoff_us, loss->last_missing, loss->last_late) < 0) goto failed;
    if (!bbr) return 0;
    const struct bbr_passive_rtt* p = &bbr->passive;
    const struct bbr_rtt_diag* d = &bbr->diag_rtt;
    if (strbuf_addf(text,
        "  TX STARTUP peak_rtt_us=%s max_drop_us=%s max_slack_us=%u plateau_deferred=%s\n"
        "  TX PASSIVE_RTT window_us=%s anchor_us=%s jitter_us=%s checked=%u growth=%u matched=%u skipped=%u last=%s\n",
        BBR_RTT(bbr->startup_peak_us), BBR_TEXT(bbr->startup_drop_us, bbr->startup_peak_us ? NULL : "n/a"),
        bbr->diag_startup_slack_us, bbr->diag_startup_deferred ? "yes" : "no",
        BBR_TEXT(2 * p->half_us, p->origin_us ? NULL : "n/a"), BBR_RTT(p->anchor_us),
        BBR_TEXT(p->jitter_us, p->origin_us ? NULL : "n/a"), p->checked, p->growth, p->matched, p->skipped,
        p->reason ? p->reason : "no-history") < 0) goto failed;
    if (d->method) {
        uint64_t now_tb = now_us / 100;
        if (strbuf_addf(text,
            "  TX PROBE_RTT method=%s result=%s passive=%s reason=%s age_ms=%s\n"
            "    base_us=%s jitter_us=%s last_step_pct=%s\n",
            d->method, d->result ? d->result : "running", d->passive ? d->passive : "n/a", d->reason ? d->reason : "n/a",
            BBR_TEXT((now_tb - d->at_tb) / 10, now_tb < d->at_tb ? "n/a" : NULL),
            BBR_RTT(d->base_us), BBR_TEXT(d->jitter_us, !strcmp(d->method, "rebase") ? "n/a" : NULL),
            BBR_MEASURED(d->pct)) < 0) goto failed;
    } else if (strbuf_addf(text, "  TX PROBE_RTT method=none\n") < 0) goto failed;
    return 0;
failed:
    DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot append UDP monitoring data path=%u bytes=%zu",
        link->etcp->log_name, link->local_link_id, text->len);
    return -1;
}

static int bbr_metric_length(const struct ETCP_LINK* link, char* out, int length, size_t capacity) {
    if (length >= 0 && (size_t)length < capacity) return length;
    DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] BBR diagnostics formatting failed path=%u link_gen=%llu bytes=%d cap=%zu",
        link->etcp->log_name, link->local_link_id, (unsigned long long)link->diagnostic_id, length, capacity);
    out[0] = '\0';
    return -1;
}

int etcp_bbr_format_metrics(const struct ETCP_LINK* link, uint64_t now_tb, const char* separator, char* out) {
    const struct ETCP_CONN* conn = link->etcp;
    const struct bbr* bbr = link->bbr;
    int n = snprintf(out, ETCP_BBR_METRICS_TEXT_SIZE,
        "peer=%016llX conn_gen=%llu path=%u link_gen=%llu at_tb=%llu",
        (unsigned long long)conn->peer_node_id, (unsigned long long)conn->diagnostic_id, link->local_link_id,
        (unsigned long long)link->diagnostic_id, (unsigned long long)now_tb);
    if (bbr_metric_length(link, out, n, ETCP_BBR_METRICS_TEXT_SIZE) < 0) return -1;
    size_t left = ETCP_BBR_METRICS_TEXT_SIZE - (size_t)n;
    if (!bbr) {
        int extra = snprintf(out + n, left, " BBR=unavailable");
        return bbr_metric_length(link, out, extra, left) < 0 ? -1 : n + extra;
    }

    const struct bbr_cwnd_snapshot* cwnd = &bbr->cwnd_snapshot;
    const int udp = etcp_forward_udp(link);
    uint32_t bw_max = bbr->bw_hi[0] > bbr->bw_hi[1] ? bbr->bw_hi[0] : bbr->bw_hi[1];
    uint32_t bw = bw_max < bbr->bw_lo ? bw_max : bbr->bw_lo;
    const char* model_cap_note = !cwnd->model_cap ? "n/a" : cwnd->model_cap == UINT32_MAX ? "unbounded" : NULL;
    int extra = snprintf(out + n, left,
        " state=%s phase=%s bootstrap=%s last_event=%llu%s"
        "flight_B=%u applied_cwnd_B=%u config_cap_B=%u inflight_hi_B=%s inflight_lo_B=%s%s"
        "last_ack_cwnd_B: input=%s target=%s after_target=%s model_cap=%s output=%s%s"
        "model_bw_Bps=%s max_bw_Bps=%s bw_lo_Bps=%s round_peak_Bps=%s model_pacing_Bps=%s applied_pacing_Bps=%s%s"
        "data_rtt_us=%s data_jitter_us=%s min_rtt_us=%s probe_min_rtt_us=%s",
        link->link_status ? "live" : "last-known", bbr_diag_phase_name(bbr_diagnostic_phase(bbr)),
        bbr->bootstrap_active ? "yes" : "no", (unsigned long long)bbr->diag_seq, separator,
        link->inflight_bytes, link->inflight_lim_bytes, conn->max_inflight, BBR_BOUND(bbr->inflight_hi),
        BBR_BOUND(bbr->inflight_lo), separator, BBR_MEASURED(cwnd->input), BBR_MEASURED(cwnd->target),
        BBR_MEASURED(cwnd->after_target), BBR_TEXT(cwnd->model_cap, model_cap_note), BBR_MEASURED(cwnd->output), separator,
        BBR_MEASURED(bbr_bw_bytes_per_sec(bw)), BBR_MEASURED(bbr_bw_bytes_per_sec(bw_max)),
        BBR_TEXT(bbr_bw_bytes_per_sec(bbr->bw_lo), bbr->bw_lo == UINT32_MAX ? "unbounded" : NULL),
        BBR_MEASURED(bbr_bw_bytes_per_sec(bbr->bw_latest)), BBR_MEASURED(udp ? link->bbr_model_pacing : link->bbr_pacing_rate),
        BBR_MEASURED(link->bbr_pacing_rate), separator, BBR_RTT(link->data_rtt_us),
        BBR_TEXT(link->data_jitter_us, link->data_rtt_us ? NULL : "n/a"), BBR_RTT(bbr->min_rtt_us), BBR_RTT(bbr->probe_rtt_min_us));
    if (bbr_metric_length(link, out, extra, left) < 0) return -1;
    n += extra;
    if (!udp) return n;

    const struct bbr_udp_probe* probe = &bbr->udp;
    const struct bbr_delivery_filter* f = &bbr->delivery_filter;
    uint64_t left_tb = probe->deadline_tb > now_tb ? probe->deadline_tb - now_tb : 0;
    const char* probe_state = !probe->deadline_tb ? "idle" : left_tb ? "active" : "expired";
    left = ETCP_BBR_METRICS_TEXT_SIZE - (size_t)n;
    extra = snprintf(out + n, left,
        "%sUDP nominal_cwnd_B=%s model_cwnd_B=%s safe_cwnd_B=%s safe_pacing_Bps=%s"
        " drain_cwnd_B=%s drain_pacing_Bps=%s%s"
        "UDP probe=%s probe_cwnd_B=%s probe_pacing_Bps=%s probe_remaining_us=%s last_ack_wait=%s value=%s limit=%s rx_rate_note=%s"
        " filtered_Bps=%s filter_window_us=%u filter_span_us=%u filter_spread_us=%s filter_variation_pm=%s",
        separator, BBR_MEASURED(link->bbr_nominal_cwnd), BBR_MEASURED(link->bbr_model_cwnd), BBR_MEASURED(probe->safe_cwnd),
        BBR_MEASURED(probe->safe_rate), BBR_MEASURED(probe->draining ? probe->drain_cwnd : 0),
        BBR_MEASURED(probe->draining ? probe->drain_rate : 0), separator, probe_state,
        BBR_MEASURED(probe->deadline_tb ? probe->step_cwnd : 0), BBR_MEASURED(probe->deadline_tb ? probe->step_rate : 0),
        BBR_TEXT(left_tb * 100, probe->deadline_tb ? NULL : "n/a"), bbr->diag_wait ? bbr->diag_wait : "none",
        bbr_diag_wait_value(bbr, bbr->diag_value).text, bbr_diag_wait_value(bbr, bbr->diag_limit).text,
        bbr->diag_forward_rate_reason ? bbr->diag_forward_rate_reason : "none-reported",
        BBR_MEASURED(f->rate), f->window_us, f->span_us, BBR_TEXT(f->spread_us, f->spread_count >= 5 ? NULL : "n/a"),
        BBR_TEXT(f->variation_pm, f->variation_count >= 3 ? NULL : "n/a"));
    return bbr_metric_length(link, out, extra, left) < 0 ? -1 : n + extra;
}

int etcp_bbr_format_last_event(const struct ETCP_LINK* link, char* out) {
    const struct bbr* bbr = link->bbr;
    if (!bbr || !bbr->diag_seq) { out[0] = '\0'; return 0; }
    const struct bbr_diag_event* e = &bbr->diag_history[(bbr->diag_seq - 1) % BBR_DIAG_HISTORY];
    const int sampled = e->sample_flight || e->loss_threshold || e->rtt_us || e->delivery_Bps;
    int n = snprintf(out, ETCP_BBR_METRICS_TEXT_SIZE, "event=%llu at_tb=%llu phase=%s->%s reason=%s "
        "hi_B=%s->%s lo_B=%s->%s cwnd_B=%s->%s flight_B=%s rtt_us=%s delivery_Bps=%s loss_B=%s/%s source=%s",
        (unsigned long long)bbr->diag_seq, (unsigned long long)e->at_tb,
        bbr_diag_phase_name(e->from), bbr_diag_phase_name(e->to), bbr_diag_reason_name(e->reason),
        BBR_BOUND(e->hi_before), BBR_BOUND(e->hi_after), BBR_BOUND(e->lo_before), BBR_BOUND(e->lo_after),
        BBR_MEASURED(e->cwnd_before), BBR_MEASURED(e->cwnd_after), BBR_TEXT(e->flight, sampled ? NULL : "n/a"),
        BBR_RTT(e->rtt_us), BBR_MEASURED(e->delivery_Bps), BBR_TEXT(e->loss_bytes, sampled ? NULL : "n/a"),
        BBR_TEXT(e->loss_threshold, sampled ? NULL : "n/a"), bbr_diag_loss_name(e->loss_sources));
    return bbr_metric_length(link, out, n, ETCP_BBR_METRICS_TEXT_SIZE);
}

/* Основная причина ожидания по времени с очередью DATA за этот интервал. */
static const char* tx_wait_reason(const struct ETCP_LINK* link) {
    uint64_t paced = link->tx_report.pacing_us, cwnd = link->tx_report.cwnd_us, io = link->tx_report.io_us;
    if (link->tx_report.late_us > paced && link->tx_report.late_us > cwnd && link->tx_report.late_us > io) return "pacer-late";
    if (io && io >= cwnd && io >= paced) return "driver";
    if (cwnd > paced) return "cwnd";
    return paced ? "pacing" : "none";
}

void etcp_bbr_log_metrics(const struct ETCP_LINK* link, uint64_t now_us, uint64_t elapsed_us, uint64_t acked) {
    const struct bbr* b = link->bbr;
    if (!b || !elapsed_us || !debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_ETCP)) return;
    char udp[384] = "";
    if (etcp_forward_udp(link)) {
        int n = snprintf(udp, sizeof(udp), " filtered_Bps=%s probes=%u accepted=%u rollback=%u "
            "peer_rx_paced_B=%llu local_rx_data_B=%llu local_rx_parity_B=%llu local_rx_feedback_B=%llu",
            BBR_MEASURED(b->delivery_filter.rate), link->tx_report.probes, link->tx_report.accepted, link->tx_report.rollbacks,
            (unsigned long long)link->peer_rx_paced_bytes, (unsigned long long)link->rx_data_bytes,
            (unsigned long long)link->rx_parity_bytes, (unsigned long long)link->rx_feedback_bytes);
        if (bbr_metric_length(link, udp, n, sizeof(udp)) < 0) return;
        if (b->diag_wait) {
            int extra = snprintf(udp + n, sizeof(udp) - n, " last_ack_wait=%s value=%s limit=%s%s%s", b->diag_wait,
                bbr_diag_wait_value(b, b->diag_value).text, bbr_diag_wait_value(b, b->diag_limit).text,
                b->diag_forward_rate_reason ? " rx_rate_note=" : "", b->diag_forward_rate_reason ? b->diag_forward_rate_reason : "");
            if (bbr_metric_length(link, udp, extra, sizeof(udp) - n) < 0) return;
        }
    }
    const struct ETCP_CONN* conn = link->etcp;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "BBR state peer=%016llX conn_gen=%llu path=%u link_gen=%llu at_tb=%llu last_event=%llu "
        "phase=%s delivery_Bps=%llu pacing_Bps=%u flight_B=%u/%u data_rtt_us=%s min_rtt_us=%s "
        "wait=%s lost_B=%llu source=%s%s",
        (unsigned long long)conn->peer_node_id, (unsigned long long)conn->diagnostic_id, link->local_link_id,
        (unsigned long long)link->diagnostic_id, (unsigned long long)(now_us / 100), (unsigned long long)b->diag_seq,
        b->bootstrap_active ? "BOOTSTRAP" : bbr_diag_phase_name(bbr_diagnostic_phase(b)),
        (unsigned long long)(acked * 1000000 / elapsed_us), link->bbr_pacing_rate, link->inflight_bytes, link->inflight_lim_bytes,
        BBR_RTT(link->data_rtt_us), BBR_RTT(b->min_rtt_us), tx_wait_reason(link), (unsigned long long)link->tx_report.lost_bytes,
        bbr_diag_loss_name(link->tx_report.loss_sources), udp);
    if (debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_ETCP)) {
        char text[ETCP_BBR_METRICS_TEXT_SIZE];
        if (etcp_bbr_format_metrics(link, now_us / 100, " | ", text) >= 0) DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "BBR model %s", text);
    }
}

/* Публикация после применения лимитов на ACK, по таймеру или при reset. Стенд видит и короткие шаги между срезами. */
static void etcp_bbr_publish_event(struct ETCP_LINK* link) {
    const struct ETCP_CONN* conn = link->etcp;
    const struct bbr* b = link->bbr;
    const struct bbr_diag_event* e = &b->diag_history[(b->diag_seq - 1) % BBR_DIAG_HISTORY];
    if (conn->diagnostic_on_bbr_event) conn->diagnostic_on_bbr_event(link, b->diag_seq, e);
    if (e->to == BBR_DIAG_RTT && e->from != e->to && b->udp.rebase)
        DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[%s] BBR path=%u drain timeout, rechecking baseline min_rtt_us=%s flight_B=%u",
            conn->log_name, link->local_link_id, BBR_RTT(b->min_rtt_us), link->inflight_bytes);
    if (!debug_should_output(DEBUG_LEVEL_DEBUG, DEBUG_CATEGORY_ETCP)) return;
    int start = e->to == BBR_DIAG_CRUISE_PROBE && e->from != e->to;
    int accepted = e->reason == BBR_DIAG_PROBE_ACCEPTED;
    if (start) link->tx_report.probes++;
    if (accepted) link->tx_report.accepted++;
    else if (e->from == BBR_DIAG_CRUISE_PROBE && e->to != e->from) link->tx_report.rollbacks++;

    int trace = debug_should_output(DEBUG_LEVEL_TRACE, DEBUG_CATEGORY_ETCP);
    int frequent = e->reason == BBR_DIAG_LOSS_BOUNDS || e->reason == BBR_DIAG_FEEDBACK_TIMEOUT ||
        e->reason == BBR_DIAG_NO_DATA || e->reason == BBR_DIAG_PROBE_QUEUE_GUARD || e->from == e->to;
    if (!trace && (start || accepted)) return;
    if (frequent && e->reason < 32 && e->reason != BBR_DIAG_RESET) {
        uint32_t bit = 1u << e->reason;
        if (!trace && (link->tx_report.reported_reasons & bit)) return;
        link->tx_report.reported_reasons |= bit;
    }
    char detail[256] = "";
    int n = 0;
    if ((e->from == BBR_DIAG_RTT || e->to == BBR_DIAG_RTT) && b->diag_rtt.method) {
        const struct bbr_rtt_diag* r = &b->diag_rtt;
        n = snprintf(detail, sizeof(detail), " method=%s passive=%s check=%s result=%s min_rtt_us=%s",
            r->method, r->passive ? r->passive : "n/a", r->reason ? r->reason : "n/a",
            r->result ? r->result : "running", BBR_RTT(b->min_rtt_us));
    } else if (e->reason == BBR_DIAG_FORWARD_LOSS) {
        n = snprintf(detail, sizeof(detail), " marks=%s missing=%u missing_p95=%u safe_Bps=%u",
            bbr_diag_marks(e->forward.marks).text, e->forward.missing, e->forward.missing_p95, b->udp.safe_rate);
    } else if (e->reason == BBR_DIAG_FORWARD_QUEUE || e->reason == BBR_DIAG_PROBE_QUEUE_GUARD) {
        n = snprintf(detail, sizeof(detail), " marks=%s extra_us=%u forward_jitter_us=%u safe_Bps=%u",
            bbr_diag_marks(e->forward.marks).text, e->forward.delay_us, e->forward.jitter_us, b->udp.safe_rate);
    } else if (e->reason == BBR_DIAG_STARTUP_DELAY) {
        n = snprintf(detail, sizeof(detail), " rtt_us=%s min_rtt_us=%s budget_us=%u",
            BBR_RTT(e->rtt_us), BBR_RTT(b->min_rtt_us), b->startup_queue_budget_us);
    } else if (e->reason == BBR_DIAG_FEEDBACK_TIMEOUT) {
        n = snprintf(detail, sizeof(detail), " trigger=%s safe_Bps=%u", e->sample_flight ? "ACK" : "timer", b->udp.safe_rate);
    } else if (e->loss_bytes || e->loss_sources) {
        n = snprintf(detail, sizeof(detail), " lost_B=%u threshold_B=%u source=%s hi_B=%s->%s lo_B=%s->%s",
            e->loss_bytes, e->loss_threshold, bbr_diag_loss_name(e->loss_sources), BBR_BOUND(e->hi_before), BBR_BOUND(e->hi_after),
            BBR_BOUND(e->lo_before), BBR_BOUND(e->lo_after));
    } else if (e->delivery_Bps) {
        n = snprintf(detail, sizeof(detail), " delivery_Bps=%u rtt_us=%s", e->delivery_Bps, BBR_RTT(e->rtt_us));
    }
    if (bbr_metric_length(link, detail, n, sizeof(detail)) < 0) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "BBR path=%u event=%llu at_tb=%llu phase=%s->%s reason=%s%s "
        "flight_B=%u/%u pacing_Bps=%u peer=%016llX conn_gen=%llu link_gen=%llu",
        link->local_link_id, (unsigned long long)b->diag_seq, (unsigned long long)e->at_tb,
        bbr_diag_phase_name(e->from), bbr_diag_phase_name(e->to), bbr_diag_reason_name(e->reason), detail,
        link->inflight_bytes, link->inflight_lim_bytes, link->bbr_pacing_rate, (unsigned long long)conn->peer_node_id,
        (unsigned long long)conn->diagnostic_id, (unsigned long long)link->diagnostic_id);
    if (!trace) return;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "BBR path=%u event=%llu hi_B=%s->%s lo_B=%s->%s model_cwnd_B=%s->%s "
        "sample_flight_B=%u window_limited=%u delivery_Bps=%s rtt_us=%s min_rtt_us=%s lost_B=%u threshold_B=%u "
        "source=%s marks=%s multiple_data=%u extra_us=%u forward_jitter_us=%u missing=%u missing_p95=%u",
        link->local_link_id, (unsigned long long)b->diag_seq, BBR_BOUND(e->hi_before), BBR_BOUND(e->hi_after),
        BBR_BOUND(e->lo_before), BBR_BOUND(e->lo_after), BBR_MEASURED(e->cwnd_before), BBR_MEASURED(e->cwnd_after),
        e->sample_flight, e->cwnd_limited, BBR_MEASURED(e->delivery_Bps), BBR_RTT(e->rtt_us), BBR_RTT(b->min_rtt_us),
        e->loss_bytes, e->loss_threshold, bbr_diag_loss_name(e->loss_sources), bbr_diag_marks(e->forward.marks).text,
        e->forward.multiple_data, e->forward.delay_us, e->forward.jitter_us, e->forward.missing, e->forward.missing_p95);
    if (e->probe.started_tb)
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "BBR path=%u event=%llu probe_us=%llu rounds=%u hi_start_B=%s acked_bytes=%llu "
            "window_limited_B=%llu at_hi_B=%llu lost_B=%llu source=%s", link->local_link_id, (unsigned long long)b->diag_seq,
            (unsigned long long)(e->at_tb - e->probe.started_tb) * 100, e->probe.rounds, BBR_BOUND(e->probe.hi_start),
            (unsigned long long)e->probe.acked_bytes, (unsigned long long)e->probe.limited_bytes, (unsigned long long)e->probe.at_hi_bytes,
            (unsigned long long)e->probe.lost_bytes, bbr_diag_loss_name(e->probe.loss_sources));
}

#undef BBR_RTT
#undef BBR_MEASURED
#undef BBR_BOUND
#undef BBR_TEXT

/* Истёкшая ступень должна быть отменена, даже если обратный канал целиком замолчал. */
static void etcp_forward_timeout(void* arg) {
    struct ETCP_LINK* link = arg;
    link->forward_timer = NULL; link->forward_timer_tb = 0;
    uint32_t cwnd, pace;
    if (link->closing || link->etcp->close_requested) return;
    if (link->adaptive ? adaptive_expire(link->bbr, &cwnd, &pace) : bbr_udp_probe_expire(link->bbr, &cwnd, &pace)) {
        etcp_bbr_apply_limits(link, cwnd, pace);
        etcp_bbr_publish_event(link);
    }
}

static void etcp_forward_arm(struct ETCP_LINK* link) {
    uint64_t deadline = link->bbr->udp.deadline_tb;
    if (deadline == link->forward_timer_tb) return;
    if (link->forward_timer) uasync_cancel_timeout(link->etcp->instance->ua, link->forward_timer);
    link->forward_timer = NULL; link->forward_timer_tb = 0;
    if (!deadline) return;
    uint64_t now = get_time_tb();
    if (deadline > now)
        link->forward_timer = uasync_set_timeout(link->etcp->instance->ua, (int)(deadline - now), link, etcp_forward_timeout, "udp_probe");
    if (link->forward_timer) link->forward_timer_tb = deadline;
    else {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] UDP probe timer unavailable path=%u; rollback", link->etcp->log_name, link->local_link_id);
        etcp_forward_timeout(link);
    }
}

void etcp_tx_apply_bbr_step(struct ETCP_LINK* link, uint32_t cwnd, uint32_t pacing, uint64_t previous_seq) {
    etcp_bbr_apply_limits(link, cwnd, pacing);
    if (link->bbr->diag_seq != previous_seq) etcp_bbr_publish_event(link);
    if (etcp_forward_udp(link)) etcp_forward_arm(link);
}

void etcp_tx_link_start_bbr(struct ETCP_LINK* link) {
    uint32_t cwnd, pacing;
    uint32_t udp_mss = etcp_forward_udp(link) ? link->etcp->normalizer->frag_size : 0;
    if (link->adaptive) adaptive_start(link, udp_mss, &cwnd, &pacing);
    else bbr_start_bootstrap(link->bbr, udp_mss, &cwnd, &pacing);
    etcp_bbr_apply_limits(link, cwnd, pacing);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] BBR bootstrap path=%u RTT=unknown cwnd=%u/%u pacing_Bps=%u",
        link->etcp->log_name, link->local_link_id, link->inflight_lim_bytes, cwnd, link->bbr_pacing_rate);
}

static void tx_link_clear(struct ETCP_LINK* link, int retry) {
    data_history_reset(link);
    if (link->retry_due_us) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] cancel retry on path reset link=%u queued=%u requeue=%d",
            link->etcp->log_name, link->local_link_id, link->queued_retries, retry);
        if (retry) etcp_conn_wake_sender(link->etcp);
    }
    link->path_check = (struct etcp_path_check){0};
    link->path_echo = link->data_ack_us = 0;
    link->retry_due_us = link->retrans_deadline_us = 0;
    link->retry_probe = 0;
    if (link->retrans_timer) {
        uasync_cancel_timeout(link->etcp->instance->ua, link->retrans_timer); link->retrans_timer = NULL;
    }
    if (link->forward_timer) uasync_cancel_timeout(link->etcp->instance->ua, link->forward_timer);
    link->forward_timer = NULL; link->forward_timer_tb = 0;
    link->forward_ref_tx_us = link->forward_feedback_serial = link->forward_feedback_ack_us = 0;
    link->forward_ref_sent_us = 0;
    link->forward_feedback_us = 0; link->forward_feedback = (struct bbr_forward_sample){0};
    link->forward_rebase_stamp_tb = link->forward_ref_generation = 0;
    link->forward_rx = (struct ETCP_FORWARD_RX){0};
    while (link->attempts && link->attempts->head)
        attempt_retire(link, (struct ETCP_TX_ATTEMPT*)link->attempts->head, ATTEMPT_NO_LOSS, retry);
    while (link->ack_q && link->ack_q->head) queue_entry_free(queue_data_get(link->ack_q));
    if (link->shaper_timer) {
        uasync_cancel_timeout(link->etcp->instance->ua, link->shaper_timer); link->shaper_timer = NULL;
    }
    link->shaper_load_time_tb = get_time_tb(); link->shaper_sub_nanotime = 0;
    link->bbr_pacing_rate = link->bandwidth = 0;
    link->bbr_model_cwnd = link->bbr_model_pacing = link->bbr_nominal_cwnd = 0;
    link->data_rtt_us = link->data_jitter_us = link->bbr_lost_bytes_since_ack = 0;
    link->bbr_loss_sources = 0;
    link->timestamp_rtt_us = 0; link->timestamp_jitter_valid = 0;
    link->data_rtt_sample_us = 0; link->data_jitter_valid = 0; link->data_rto_floor_us = 0;
    if (link->tx_stalled) DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] clear stalled path on reset link=%u",
        link->etcp->log_name, link->local_link_id);
    link->data_rto_streak = link->tx_stalled = 0; link->tx_stalled_since_us = 0;
    link->ack_reply_pending = 0;
    link->ack_group = link->ack_hold_us = 0;
    link->tx_link_serial = 0;
    if (link->adaptive) {
        clear_silent_rto(link, "path reset");
        link->adaptive->rto_through = 0;
    }
    etcp_ack_repeat_carrier_reset(link);
    if (link->ack_repeat_tx) u_free(link->ack_repeat_tx);
    link->ack_repeat_tx = NULL; link->ack_repeat_tx_warned = 0;
    etcp_rs_reset(link);
    link->loss_history_next = link->loss_history_count = 0;
    rx_loss_stats_reset(link); rx_loss_reset(link);
    memset(&link->rx_order, 0, sizeof(link->rx_order));
    link->delivered_bytes = link->acked_bytes = link->acked_packets = 0;
    memset(&link->tx_report, 0, sizeof(link->tx_report));
    link->timeline.epoch++;
    link->rx_payload_bytes = link->rx_data_bytes = link->rx_data_time_us = 0;
    link->rx_parity_bytes = link->rx_parity_time_us = 0;
    link->rx_feedback_bytes = link->rx_feedback_at_point = 0;
    link->peer_rx_paced_bytes = link->peer_rx_paced_time_us = 0;
    link->window_rx = (struct ETCP_WINDOW_RX_POINT){0};
    memset(&link->ack_timing, 0, sizeof(link->ack_timing));
    link->bootstrap_rx = link->bootstrap_entry = (struct ETCP_BOOTSTRAP_POINT){0};
    link->bootstrap_ack_us = link->bootstrap_tail = 0;
    link->last_ack_time_us = get_time_us(); link->first_tx_time_us = 0;
    link->cwnd_limited = 0;
}

void etcp_tx_link_reset(struct ETCP_LINK* link, int retry) {
    tx_link_clear(link, retry);
    if (link->bbr && link->etcp->normalizer) {
        uint32_t budget = link->bbr->startup_queue_budget_us;
        bbr_init(link->bbr); link->bbr->startup_queue_budget_us = budget;
        etcp_tx_link_start_bbr(link);
        if (link->bbr->diag_seq) etcp_bbr_publish_event(link);
    }
}

void etcp_tx_link_destroy(struct ETCP_LINK* link) {
    tx_link_clear(link, !link->etcp->close_requested && link->etcp->state != 2);
    if (link->adaptive) { u_free(link->adaptive); link->adaptive = NULL; }
    if (link->attempts) queue_free(link->attempts);
    if (link->ack_q) queue_free(link->ack_q);
    link->attempts = link->ack_q = NULL;
}

void etcp_tx_link_requeue(struct ETCP_LINK* link) {
    etcp_tx_cancel_check(link);
    struct ETCP_CONN *conn = link->etcp;
    link->retry_probe = 0;
    if (link->retry_due_us) etcp_tx_defer_retries(link, 0);
    while (!link->closing && !conn->close_requested && link->attempts && link->attempts->head)
        attempt_retire(link, (struct ETCP_TX_ATTEMPT *)link->attempts->head, ATTEMPT_NO_LOSS, 1);
    if (!link->closing && !conn->close_requested) etcp_tx_conn_update_rto(conn);
}

struct ETCP_TX_ATTEMPT* etcp_tx_prepare(struct ETCP_LINK* link, struct INFLIGHT_PACKET* packet) {
    struct ETCP_CONN* conn = link->etcp;
    if (conn->active_attempts >= 2 * MAX_INFLIGHT_SIZE || link->attempts->count >= MAX_INFLIGHT_SIZE) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] transmission attempt budget exhausted: total=%u path=%u count=%d",
            conn->log_name, conn->active_attempts, link->local_link_id, link->attempts->count);
        return NULL;
    }
    if (packet->attempt_count == UINT16_MAX) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] attempt numbers exhausted seq=%u count=%u; restarting stream",
            conn->log_name, packet->seq, packet->attempt_count);
        etcp_conn_fatal_reinit(conn, "attempt numbers exhausted"); return NULL;
    }
    if (!link->tx_link_serial || (uint32_t)link->tx_link_serial == UINT32_MAX) {
        if (conn->tx_link_generation == ETCP_LINK_GENERATION_MAX) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] DATA path generations exhausted path=%u", conn->log_name, link->local_link_id);
            etcp_conn_fatal_reinit(conn, "DATA path generations exhausted"); return NULL;
        }
        if (link->tx_link_serial) etcp_rs_tx_generation(link);
        if (link->ack_repeat_tx) {
            struct ETCP_ACK_REPEAT_TX* tx = link->ack_repeat_tx;
            memset(tx->slot, 0, tx->size * sizeof(*tx->slot)); memset(tx->occupied, 0, sizeof(tx->occupied));
            link->ack_repeat_tx_warned = 0;
        }
        link->tx_link_serial = ((uint64_t)++conn->tx_link_generation << 40) | ((uint64_t)link->local_link_id << 32);
        link->loss_history_next = link->loss_history_count = 0;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] DATA path generation=%u path=%u", conn->log_name,
            conn->tx_link_generation, link->local_link_id);
    }
    struct ETCP_TX_ATTEMPT* attempt = (struct ETCP_TX_ATTEMPT*)queue_entry_new_from_pool(conn->attempt_pool);
    if (!attempt) { DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate transmission attempt", conn->log_name); return NULL; }
    attempt->attempt_id = etcp_tx_attempt_id(packet->seq, ++packet->attempt_count);
    attempt->link_serial = link->tx_link_serial + 1;
    attempt->seq = packet->seq; attempt->ll.len = packet->ll.len;
    if (queue_data_put_with_index(link->attempts, &attempt->ll) < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot index transmission attempt", conn->log_name); return NULL;
    }
    link->inflight_bytes += packet->ll.len; link->inflight_packets++; packet->active_attempts++; conn->active_attempts++;
    return attempt;
}

void etcp_tx_complete(struct ETCP_DGRAM* dgram, int success) {
    struct ETCP_LINK* link = dgram->link;
    struct ETCP_CONN* conn = link->etcp;
    if (success) {
        repeat_commit(dgram);
        for (unsigned i = 0; i < dgram->ack_count; ++i) {
            struct ll_entry* ack = queue_data_get(dgram->link->ack_q);
            if (!ack) { DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "TX commit: missing prepared ACK"); break; }
            if (dgram->feedback_ordinal) repeat_archive(link, ((struct ACK_PACKET*)ack)->link_serial, dgram->feedback_ordinal);
            queue_entry_free(ack);
        }
        if (dgram->commit_timestamp) dgram->link->last_recv_updated = 0;
        if (dgram->commit_forward_ref) {
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] UDP sent RTT reference_us=%u previous_us=%u",
                link->local_link_id, dgram->commit_forward_ref, link->forward_ref_sent_us);
            link->forward_ref_sent_us = dgram->commit_forward_ref;
            link->forward_ref_tx_us = get_time_us() + 500000;
        }
        if (dgram->commit_gap || dgram->gap_repeat_mask) rx_gap_commit(dgram);
        if (dgram->rs_feedback_offset) etcp_rs_feedback_commit(link, dgram->data + dgram->rs_feedback_offset);
        if (dgram->loss_report_count) {
            struct ETCP_LOSS_RX* rx = dgram->link->loss_rx;
            if (rx && dgram->loss_report_count <= rx->count) rx_loss_drop_ready(rx, dgram->loss_report_count);
            else DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] loss report commit mismatch path=%u sent=%u pending=%u",
                conn->log_name, dgram->link->local_link_id, dgram->loss_report_count, rx ? rx->count : 0);
        }
        if (dgram->commit_burst_response) dgram->link->burst_resp_pending = 0;
        if (dgram->burst_packet && ++dgram->link->burst_seq >= dgram->link->burst_count) etcp_link_burst_finish(dgram->link);
        dgram->link->ack_reply_pending = 0;
        conn->ack_till_deadline_us = 0;
        if (dgram->ack_request) dgram->link->etcp->ack_request_pending = 0;
        if (dgram->path_echo && dgram->path_echo == link->path_echo) link->path_echo = 0;
        if (dgram->path_check) path_check_sent(link, dgram->path_check);
        if (dgram->retry_probe) link->retry_probe = 0;
    }
    etcp_conn_schedule_ack(conn);
    struct ETCP_TX_ATTEMPT* attempt = dgram->attempt;
    uint64_t now = attempt ? attempt->sent_at_us : 0;
    if (!now && (attempt || dgram->rs_parity_bytes)) now = get_time_us();
    if (success && dgram->rs_parity_bytes)
        conn->rs_traffic.parity += dgram->line_bytes ? dgram->line_bytes : dgram->rs_parity_bytes;
    if (success && etcp_rs_supported(link) && (attempt || dgram->rs_parity_bytes)) etcp_rs_tx_complete(dgram, attempt, now);
    else if (!success && dgram->rs_offset) etcp_rs_tx_reject(link);
    if (!attempt) {
        if (success && link->adaptive) {
            if (link->adaptive->check_us && dgram->retry_probe) adaptive_check_sent(link->adaptive, link, get_time_us(), 0);
            // Без попытки учитываем лишь байты линии. Отдельный ACK не создаёт историю DATA и не запускает пробу.
            if (dgram->line_bytes || dgram->rs_parity_bytes)
                adaptive_sent(link->adaptive, link, dgram->line_bytes ? dgram->line_bytes : dgram->rs_parity_bytes, NULL);
        }
        return;
    }
    dgram->attempt = NULL;
    struct INFLIGHT_PACKET* packet = logical_find(conn, attempt->seq);
    if (!success) { attempt_retire(link, attempt, ATTEMPT_NO_LOSS, 0); return; }
    if (!packet || packet->state != INFLIGHT_STATE_WAIT_SEND) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] committed attempt has no ready logical packet seq=%u", conn->log_name, attempt->seq);
        abort();
    }
    if (link->path_check.granted) {
        link->path_check.granted = 0;
        link->path_check.due_us = 0;
        link->path_check.trial = attempt->link_serial;
        if (dgram->data_len > link->path_check.full_size) link->path_check.full_size = dgram->data_len;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] path trial link=%u seq=%u", conn->log_name, link->local_link_id, packet->seq);
    }
    link->tx_link_serial = attempt->link_serial;
    if (link->inflight_packets == 1) {
        link->first_tx_time_us = now; link->last_ack_time_us = now;
        link->peer_rx_paced_bytes = link->peer_rx_paced_time_us = 0;
    }
    attempt->paced_bytes = dgram->line_bytes ? dgram->line_bytes : attempt->ll.len;
    if (link->bbr && dgram->line_bytes > attempt->ll.len) {
        uint32_t extra = dgram->line_bytes - attempt->ll.len;
        uint32_t prior = link->bbr->line_overhead;
        link->bbr->line_overhead = prior ? (7*prior + extra + 4)/8 : extra;
    }
    attempt->sent_at_us = now; attempt->delivered_at_send = link->delivered_bytes;
    if (dgram->feedback_ordinal) repeat_index_add(link, attempt);
    attempt->is_retry = packet->send_count != 0;
    if (attempt->is_retry) conn->rs_traffic.retry += attempt->paced_bytes;
    else {
        conn->rs_traffic.fresh += attempt->paced_bytes;
        conn->rs_traffic.fresh_data += attempt->ll.len;
    }
    if (link->bbr && !link->adaptive && etcp_forward_udp(link))
        bbr_passive_tx(link->bbr, attempt->link_serial, now, attempt->paced_bytes, attempt->is_retry);
    link->timeline.data_tx += attempt->ll.len;
    link->timeline.retries += attempt->is_retry;
    attempt->delivered_time_us = link->last_ack_time_us; attempt->first_tx_us = link->first_tx_time_us;
    attempt->inflight_at_send = link->inflight_bytes;
    attempt->peer_rx_bytes_at_send = link->peer_rx_paced_bytes;
    attempt->peer_rx_time_at_send = link->peer_rx_paced_time_us;
    struct PKTNORM* pn = conn->normalizer;
    attempt->is_app_limited = !conn->stream_queued_bytes && !conn->input_queue->count && conn->input_send_q->count == 1 &&
        (!pn || (!pn->input->count && !pn->pending && !pn->data_ptr));
    if (link->bbr && link->bbr->mode == BBR_PROBE_RTT) attempt->is_app_limited = 1;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] sent seq=%u attempt=%u path=%u previous=%u bytes=%u flight=%u/%u sent_at_us=%llu",
        conn->log_name, packet->seq, (unsigned)(uint16_t)attempt->attempt_id, link->local_link_id,
        packet->last_link ? packet->last_link->local_link_id : 0, packet->ll.len, link->inflight_bytes, link->inflight_packets,
        (unsigned long long)attempt->sent_at_us);
    if (packet->last_attempt_id && packet->last_link) packet->last_link->total_retransmissions++;
    if (packet->send_count) conn->diagnostic_retries++;
    packet->send_hist[packet->send_count % 8] = link->local_link_id;
    if (packet->send_count != UINT32_MAX) packet->send_count++;
    if (etcp_packet_link_used(packet, link->local_link_id)) {
        memset(packet->used_links, 0, sizeof(packet->used_links));
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] retry starts new path round seq=%u link=%u", conn->log_name,
            packet->seq, link->local_link_id);
    }
    packet->used_links[link->local_link_id >> 3] |= 1u << (link->local_link_id & 7);
    conn->last_rr_link = link;
    etcp_tx_remove_ready(conn, packet);
    packet->last_link = link; packet->last_timestamp = now / 100; packet->last_attempt_id = attempt->attempt_id;
    packet->state = INFLIGHT_STATE_WAIT_ACK;
    if (queue_data_put_with_index(conn->input_wait_ack, &packet->ll) < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot commit logical transmission", conn->log_name);
        conn->callbacks_running++; etcp_connection_close(conn); conn->callbacks_running--; return;
    }
    etcp_tx_update_rto(link);
    if (link->adaptive && !link->closing && !conn->close_requested) {
        if (link->adaptive->check_us) adaptive_check_sent(link->adaptive, link, now, 1);
        adaptive_sent(link->adaptive, link, attempt->paced_bytes, attempt);
    }
}

static uint32_t etcp_udp_bootstrap_pair(struct ETCP_LINK* link, struct ETCP_BOOTSTRAP_POINT from,
    struct ETCP_BOOTSTRAP_POINT to, uint64_t bytes, const char* source, struct bbr_pair_diag* diag) {
    if (!from.send_us) { diag->reason = "first-point"; return 0; }
    if (to.receive_us <= from.receive_us) { diag->reason = "rx-time-order"; return 0; }
    if (!bytes || bytes > UINT32_MAX) { diag->reason = "byte-range"; return 0; }
    uint64_t tx_us = to.send_us > from.send_us ? to.send_us - from.send_us : from.send_us - to.send_us;
    uint64_t rx_us = to.receive_us - from.receive_us;
    diag->tx_us = tx_us; diag->rx_us = rx_us;
    if (tx_us > ETCP_BOOTSTRAP_TRAIN_GAP_US) { diag->reason = "tx-gap"; return 0; }
    uint64_t rate = bytes * 1000000 / (rx_us > tx_us ? rx_us : tx_us);
    uint32_t cap = rate > BBR_BOOTSTRAP_BYTES_PER_SEC ? BBR_BOOTSTRAP_BYTES_PER_SEC : (uint32_t)rate;
    diag->reason = cap ? "accepted" : "zero-rate";
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP bootstrap pair path=%u source=%s bytes=%llu TX_us=%llu RX_us=%llu seed_Bps=%u",
        link->etcp->log_name, link->local_link_id, source, (unsigned long long)bytes, (unsigned long long)tx_us,
        (unsigned long long)rx_us, cap);
    return cap;
}

/* Разные ACK дают накопленные DATA + parity и время сокета. Если весь burst в одном ACK, берём его отдельные entries. */
static uint32_t etcp_udp_bootstrap_rate(struct ETCP_LINK* link, const struct ETCP_TX_ATTEMPT* attempt, uint64_t peer_receive_us,
    uint64_t peer_ack_us, uint64_t rx_bytes, uint64_t rx_us, struct bbr_rate_sample* rs) {
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP bootstrap ACK path=%u seq=%u DATA=%u retry=%u local_TX=%llu peer_RX=%llu point=%llu/%llu",
        link->etcp->log_name, link->local_link_id, attempt->seq, (unsigned)attempt->ll.len, attempt->is_retry,
        (unsigned long long)attempt->sent_at_us, (unsigned long long)peer_receive_us, (unsigned long long)rx_bytes,
        (unsigned long long)rx_us);
    uint32_t mss = link->etcp->normalizer->frag_size;
    if (!peer_receive_us || attempt->is_retry || attempt->ll.len < mss / 2) {
        rs->bootstrap_rx_pair.reason = !peer_receive_us ? "no-rx-time" : attempt->is_retry ? "retry" : "short-data";
        return 0;
    }
    rs->bootstrap_rx_pair.reason = "no-new-watermark";
    uint32_t rate = 0;
    if (rx_bytes > link->bootstrap_rx.bytes && rx_us > link->bootstrap_rx.receive_us) {
        struct ETCP_BOOTSTRAP_POINT rx = {attempt->sent_at_us, rx_us, rx_bytes}, prev = link->bootstrap_rx;
        link->bootstrap_rx = rx;
        if (rx.bytes - prev.bytes >= mss / 2) rate = etcp_udp_bootstrap_pair(link, prev, rx, rx.bytes - prev.bytes, "RX", &rs->bootstrap_rx_pair);
        else rs->bootstrap_rx_pair.reason = "short-delta";
    }
    if (rate) return rate;
    struct ETCP_BOOTSTRAP_POINT entry = {attempt->sent_at_us, peer_receive_us, attempt->paced_bytes};
    if (peer_ack_us == link->bootstrap_ack_us)
        rate = etcp_udp_bootstrap_pair(link, link->bootstrap_entry, entry, entry.bytes, "ACK-entries", &rs->bootstrap_entry_pair);
    else rs->bootstrap_entry_pair.reason = "different-ack";
    link->bootstrap_ack_us = peer_ack_us; link->bootstrap_entry = entry;
    return rate;
}

/* После освобождения последнего слота граница flight сбрасывается. Сшиваем только две
 * физические доставки, если на первом ACK следующий фрагмент уже ждал слота. В режиме восстановления
 * pacing задаёт интервал между последовательными оригиналами непрерывной очереди. */
static void udp_window_rx_rate(struct ETCP_LINK* link, const struct ETCP_TX_ATTEMPT* sample, struct bbr_rate_sample* rs,
                               int single, uint64_t bytes, uint64_t receive_us, uint64_t now) {
    struct ETCP_WINDOW_RX_POINT prev = link->window_rx;
    link->window_rx.serial = 0;
    if (!link->bbr || link->bbr->bootstrap_active || link->bbr->mode != BBR_PROBE_BW || link->bbr->cycle_idx != BBR_BW_PROBE_CRUISE ||
        !rs->interval_us || sample->is_retry || rs->lost ||
        !rs->forward_sent_tb || !rs->rtt_us || !receive_us || !bytes ||
        rs->forward.marks != (BBR_FWD_VALID | BBR_FWD_DRAINED)) return;
    enum bbr_rx_source source = BBR_RX_QUEUED_SINGLE;
    if (rs->data_pending && !sample->is_app_limited) {
        if (link->bbr->udp.paced_recovery) source = BBR_RX_PACED;
        else if (link->bbr->udp.safe_rate >= BBR_UDP_MIN_BYTES_PER_SEC) source = BBR_RX_PACED_PAIR;
    }
    if (source == BBR_RX_QUEUED_SINGLE && (!single || sample->inflight_at_send != sample->ll.len)) return;
    if (!rs->forward_rate && (source != BBR_RX_PACED_PAIR || !sample->peer_rx_time_at_send) &&
        prev.serial && prev.source == source && sample->link_serial == prev.serial + 1 && sample->seq == prev.next_seq &&
        sample->sent_at_us <= prev.resume_until_us && bytes > prev.bytes && bytes - prev.bytes == sample->paced_bytes &&
        receive_us > prev.receive_us && receive_us - prev.receive_us >= 1000) {
        uint32_t rate = (uint64_t)sample->paced_bytes * 1000000 / (receive_us - prev.receive_us);
        if (source != BBR_RX_QUEUED_SINGLE) {
            // Шейпер оплачивает первый DATA, между отметками RX доставлен второй. Размеры могут различаться.
            uint64_t tx_rate = sample->sent_at_us > prev.sent_us ?
                (uint64_t)prev.sent_bytes * 1000000 / (sample->sent_at_us - prev.sent_us) : 0;
            if (tx_rate < rate) rate = (uint32_t)tx_rate;
        }
        if (rate) { rs->forward_rate = rate; rs->rx_source = source; }
    }
    struct ETCP_CONN* conn = link->etcp;
    const struct INFLIGHT_PACKET* ready = (const struct INFLIGHT_PACKET*)conn->input_send_q->head;
    const struct ll_entry* next = ready ? &ready->ll : conn->input_queue->head;
    uint32_t next_seq = sample->seq + 1;
    uint64_t resume = now;
    if (source == BBR_RX_QUEUED_SINGLE) {
        if (!next || (ready && ready->send_count) || next->len > link->inflight_lim_bytes ||
            sample->ll.len <= link->inflight_lim_bytes - next->len) return;
        next_seq = ready ? ready->seq : conn->next_tx_id;
    } else if (link->shaper_load_time_tb > now / 100) resume = link->shaper_load_time_tb * 100;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP delivery pair path=%u type=%u serial=%llu prev=%llu sent_us=%llu "
        "prev_deadline_us=%llu now_us=%llu ready_us=%llu rtt_us=%u forward_Bps=%u line_B=%u prev_line_B=%u", conn->log_name, link->local_link_id, source,
        (unsigned long long)sample->link_serial, (unsigned long long)prev.serial, (unsigned long long)sample->sent_at_us,
        (unsigned long long)prev.resume_until_us, (unsigned long long)now, (unsigned long long)resume, rs->rtt_us, rs->forward_rate, sample->paced_bytes, prev.sent_bytes);
    link->window_rx = (struct ETCP_WINDOW_RX_POINT){.serial = sample->link_serial, .bytes = bytes, .receive_us = receive_us,
        .resume_until_us = resume + rs->rtt_us, .next_seq = next_seq, .source = source, .sent_us = sample->sent_at_us, .sent_bytes = sample->paced_bytes};
}

void etcp_tx_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint32_t receiver_delay_us,
                 uint64_t peer_rx_bytes, uint64_t peer_rx_time_us) {
    etcp_tx_ack_at(link, seq, attempt_id, receiver_delay_us, peer_rx_bytes, peer_rx_time_us, 0, 0, NULL);
}

void etcp_tx_ack_at(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint32_t receiver_delay_us,
    uint64_t peer_rx_bytes, uint64_t peer_rx_time_us, uint64_t peer_ack_us, uint64_t processed_us, const struct bbr_forward_sample* forward) {
    struct adaptive_group group = {0};
    etcp_tx_ack_entry(link, seq, attempt_id, receiver_delay_us, peer_rx_bytes, peer_rx_time_us, peer_ack_us, processed_us, forward, &group);
    if (link->adaptive && (group.count || group.highest)) etcp_tx_ack_finish(link, &group, 0);
}

void etcp_tx_ack_finish(struct ETCP_LINK* link, const struct adaptive_group* group, int progress) {
    int reschedule = link->adaptive->check_us && clear_silent_rto(link, "probe response");
    adaptive_answer(link->adaptive, link, group, progress);
    // После RTO попытки уже нет в полёте. Первое подтверждение оригинала той же эпохи
    // всё ещё доказывает доставку на этом пути, хотя замера RTT и скорости у него нет.
    if (group->count || (group->highest && adaptive_waiting(link->adaptive, link))) {
        struct adaptive_decision decision;
        if (!group->count && link->adaptive->progress_us <= link->adaptive->stall_us)
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive first delivery after silence from late ACK serial=%llu",
                link->local_link_id, (unsigned long long)group->highest);
        adaptive_ack(link->adaptive, link, group, &decision);
    }
    if (reschedule) etcp_tx_update_rto(link);
}

// За 10 с маршрут может измениться. Берём свежий минимум, а не случайный ACK на границе окна.
// Базу для расчёта окна adaptive проверяет отдельно по фактической доставке.
static void adaptive_observe_rtt(struct bbr* b, uint32_t rtt_us, uint64_t tb) {
    if (!rtt_us || rtt_us == UINT32_MAX) return;
    if (rtt_us <= b->probe_rtt_min_us || tb - b->probe_rtt_min_stamp_tb >= BBR_PROBE_RTT_WIN_MS * 10ULL) {
        b->probe_rtt_min_us = rtt_us;
        b->probe_rtt_min_stamp_tb = tb;
    }
    if (b->probe_rtt_min_us > b->min_rtt_us && tb - b->min_rtt_stamp_tb < BBR_MIN_RTT_WIN_SEC * 10000ULL) return;
    if (b->min_rtt_us != b->probe_rtt_min_us)
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive RTT minimum %u->%u us sample_us=%u",
            b->link_id, b->min_rtt_us, b->probe_rtt_min_us, rtt_us);
    b->min_rtt_us = b->probe_rtt_min_us;
    b->min_rtt_stamp_tb = b->probe_rtt_min_stamp_tb;
}

void etcp_tx_ack_entry(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint32_t receiver_delay_us,
    uint64_t peer_rx_bytes, uint64_t peer_rx_time_us, uint64_t peer_ack_us, uint64_t processed_us,
    const struct bbr_forward_sample* forward, struct adaptive_group* group) {
    struct ETCP_CONN* conn = link->etcp;
    if (!(uint16_t)attempt_id) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] ACK attempt_no=0 rejected seq=%u path=%u", conn->log_name, seq, link->local_link_id);
        return;
    }
    struct ETCP_TX_ATTEMPT* attempt = (struct ETCP_TX_ATTEMPT*)queue_find_data_by_index(link->attempts, &attempt_id);
    if (attempt && (attempt->seq != seq || !attempt->sent_at_us)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid attempt ACK path=%u key=%llu seq=%u expected=%u committed=%d",
            conn->log_name, link->local_link_id, (unsigned long long)attempt_id, seq, attempt->seq, !!attempt->sent_at_us);
        return;
    }
    if (receiver_delay_us == ETCP_ACK_RS_RECOVERED) {
        if (!etcp_rs_supported(link)) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] RS ACK on unsupported path=%u seq=%u", conn->log_name, link->local_link_id, seq);
            return;
        }
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] RS ACK path=%u seq=%u attempt=%u active=%d",
            conn->log_name, link->local_link_id, seq, (unsigned)(uint16_t)attempt_id, !!attempt);
        if (attempt) { attempt_retire(link, attempt, ATTEMPT_RS, 0); etcp_tx_update_rto(link); }
        etcp_ack_recv(conn, seq); etcp_conn_wake_sender(conn);
        return;
    }
    if (attempt) {
        struct ETCP_TX_ATTEMPT sample = *attempt;
        attempt_ack_progress(link, &sample);
        int rx_valid = peer_rx_bytes && peer_rx_time_us;
        if (!!peer_rx_bytes != !!peer_rx_time_us || (peer_ack_us && peer_rx_time_us > peer_ack_us) ||
            (rx_valid && link->peer_rx_paced_time_us &&
            ((peer_rx_bytes > link->peer_rx_paced_bytes && peer_rx_time_us < link->peer_rx_paced_time_us) ||
             (peer_rx_bytes < link->peer_rx_paced_bytes && peer_rx_time_us > link->peer_rx_paced_time_us) ||
             (peer_rx_bytes == link->peer_rx_paced_bytes && peer_rx_time_us != link->peer_rx_paced_time_us)))) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] inconsistent RX point path=%u seq=%u attempt=%u point=%llu/%llu previous=%llu/%llu peer_ack_us=%llu",
                conn->log_name, link->local_link_id, seq, (unsigned)(uint16_t)attempt_id,
                (unsigned long long)peer_rx_bytes, (unsigned long long)peer_rx_time_us,
                (unsigned long long)link->peer_rx_paced_bytes, (unsigned long long)link->peer_rx_paced_time_us, (unsigned long long)peer_ack_us);
            rx_valid = 0;
        }
        if (rx_valid && peer_rx_bytes > link->peer_rx_paced_bytes) {
            link->peer_rx_paced_bytes = peer_rx_bytes; link->peer_rx_paced_time_us = peer_rx_time_us;
        }
        int single = link->inflight_packets == 1 && link->inflight_bytes == sample.ll.len;
        int limited = link->cwnd_limited || link->inflight_bytes >= link->inflight_lim_bytes;
        attempt_retire(link, attempt, ATTEMPT_NO_LOSS, 0);
        uint64_t now = processed_us ? processed_us : get_time_us();
        uint64_t elapsed = now >= sample.sent_at_us ? now - sample.sent_at_us : 0;
        int timing_valid = 0;
        /* Локальный etcp_tx_ack работает без часов пира. У сетевого ACK обе метки обязательны. */
        int local_ack = !peer_ack_us && !processed_us && !forward;
        if (!local_ack && receiver_delay_us != UINT32_MAX) {
            if (!peer_ack_us || peer_ack_us < receiver_delay_us || peer_ack_us > INT64_MAX ||
                now < sample.sent_at_us || now > INT64_MAX || receiver_delay_us >= elapsed) {
                DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid ACK timing path=%u seq=%u attempt=%u local=%llu..%llu peer_ACK=%llu hold=%u",
                    conn->log_name, link->local_link_id, seq, (unsigned)(uint16_t)attempt_id,
                    (unsigned long long)sample.sent_at_us, (unsigned long long)now, (unsigned long long)peer_ack_us, receiver_delay_us);
            } else {
                uint64_t peer_received_us = peer_ack_us - receiver_delay_us;
                timing_valid = 1;
                link->ack_timing = (struct ETCP_ACK_TIMING){
                    .attempt_id = attempt_id, .local_send_us = sample.sent_at_us, .peer_receive_us = peer_received_us,
                    .peer_ack_us = peer_ack_us, .local_ack_us = now,
                    .forward_clock_us = (int64_t)peer_received_us - (int64_t)sample.sent_at_us,
                    .backward_clock_us = (int64_t)now - (int64_t)peer_ack_us
                };
                DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] ACK timing path=%u seq=%u attempt=%u local_send=%llu peer_receive=%llu "
                    "peer_ACK=%llu local_ACK=%llu forward_clock_us=%lld backward_clock_us=%lld hold_us=%u data_to_ack_us=%llu",
                    conn->log_name, link->local_link_id, seq, (unsigned)(uint16_t)attempt_id,
                    (unsigned long long)sample.sent_at_us, (unsigned long long)peer_received_us,
                    (unsigned long long)peer_ack_us, (unsigned long long)now,
                    (long long)link->ack_timing.forward_clock_us, (long long)link->ack_timing.backward_clock_us,
                    receiver_delay_us, (unsigned long long)elapsed);
            }
        }
        uint32_t rtt = (timing_valid || local_ack) && receiver_delay_us != UINT32_MAX && receiver_delay_us < elapsed ?
            (elapsed - receiver_delay_us > UINT32_MAX ? UINT32_MAX : (uint32_t)(elapsed - receiver_delay_us)) : 0;
        if (rtt) {
            if (!link->data_rtt_us) { link->data_rtt_us = rtt; link->data_jitter_us = rtt / 2; }
            else {
                int64_t delta = (int64_t)rtt - link->data_rtt_us;
                uint32_t deviation = delta < 0 ? (uint32_t)-delta : (uint32_t)delta;
                link->data_jitter_us += ((int64_t)deviation - link->data_jitter_us) / 4;
                link->data_rtt_us += delta / 8;
                link->data_jitter_valid = 1;
            }
            if (etcp_forward_udp(link)) {
                uint32_t floor = udp_rto_floor(link, now / 100);
                /* Серия быстрых ACK может вытеснить медленные из EWMA до их прихода.
                 * До второго замера оставляем запас стартового RTO, далее учитываем фактический пик. */
                uint32_t cap = link->data_rtt_us >= 50000 ? 100000 : 2 * link->data_rtt_us;
                if (cap < 20000) cap = 20000;
                if (timing_valid && !link->data_jitter_valid && cap > 20000) floor = cap;
                else if (timing_valid && !sample.is_retry && elapsed > 8000 && elapsed + 2000 > floor)
                    floor = elapsed >= cap ? cap : (uint32_t)elapsed + 2000;
                if (floor > cap) floor = cap;
                if (floor != link->data_rto_floor_us)
                    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP RTO floor path=%u data_to_ack_us=%llu floor_us=%u cap_us=%u first=%d",
                        conn->log_name, link->local_link_id, (unsigned long long)elapsed, floor, cap, !link->data_jitter_valid);
                link->data_rto_floor_us = floor;
            }
            link->data_rtt_sample_us = now;
        }
        link->delivered_bytes += sample.paced_bytes;
        uint64_t delivered = link->delivered_bytes - sample.delivered_at_send;
        uint64_t ack_elapsed = now - sample.delivered_time_us, send_elapsed = sample.sent_at_us - sample.first_tx_us;
        uint64_t interval = ack_elapsed > send_elapsed ? ack_elapsed : send_elapsed;
        struct bbr_rate_sample rs = {
            .delivered = delivered > UINT32_MAX ? UINT32_MAX : (uint32_t)delivered,
            .interval_us = interval > UINT32_MAX ? 0 : (uint32_t)interval,
            .rtt_us = rtt, .acked_bytes = sample.ll.len, .acked_line = sample.paced_bytes,
            .prior_delivered = (uint32_t)sample.delivered_at_send,
            .tx_in_flight = sample.inflight_at_send, .lost = (int)link->bbr_lost_bytes_since_ack, .is_app_limited = sample.is_app_limited,
            .loss_sources = link->bbr_loss_sources
        };
        rs.is_native_udp = etcp_forward_udp(link);
        if (rs.is_native_udp) {
            rs.rtt_jitter_us = link->data_jitter_us;
            if (link->bbr && !link->adaptive) bbr_passive_ack(link->bbr, sample.link_serial, sample.sent_at_us,
                timing_valid && !sample.is_retry ? rtt : 0, link->ack_timing.forward_clock_us,
                (forward ? forward->marks : 0) | (rs.lost ? BBR_FWD_LOSS : 0));
            if (link->bbr && (link->bbr->bootstrap_active ||
                (link->bbr->mode == BBR_STARTUP && sample.link_serial <= link->bootstrap_tail))) {
                rs.bootstrap_rate = etcp_udp_bootstrap_rate(link, &sample,
                    rtt && link->ack_timing.attempt_id == attempt_id ? link->ack_timing.peer_receive_us : 0,
                    peer_ack_us, rx_valid ? peer_rx_bytes : 0, rx_valid ? peer_rx_time_us : 0, &rs);
                if (link->bbr->bootstrap_active && rs.bootstrap_rate) {
                    /* При большом разбросе первая пара может попасть на разные задержки.
                     * Уточняем оценку ещё на четырёх стартовых окнах, только пока идёт STARTUP. */
                    unsigned extra = link->data_jitter_valid && link->data_jitter_us > BBR_UDP_STARTUP_JITTER_US ? 4 * BBR_UDP_BOOTSTRAP_MSS : 0;
                    link->bootstrap_tail = link->tx_link_serial + extra;
                    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] UDP bootstrap path=%u seed_Bps=%u jitter_us=%u extra_packets=%u",
                        conn->log_name, link->local_link_id, rs.bootstrap_rate, link->data_jitter_us, extra);
                }
            }
            struct PKTNORM* pn = conn->normalizer;
            rs.pacer_slack_us = 2 * SHAPER_BURST_DELAY_TB * 100;
            rs.window_limit = conn->max_inflight;
            rs.data_pending = conn->stream_queued_bytes || conn->input_queue->count || conn->input_send_q->count ||
                (pn && (pn->input->count || pn->pending || pn->data_ptr));
            if (forward && peer_ack_us && peer_ack_us >= link->forward_feedback_ack_us &&
                sample.link_serial > link->forward_feedback_serial && elapsed && elapsed <= UINT32_MAX) {
                link->forward_feedback_serial = sample.link_serial;
                link->forward_feedback_ack_us = peer_ack_us;
                link->forward_feedback = *forward;
                link->forward_feedback_us = (forward->marks & BBR_FWD_VALID) ? now : 0;
                rs.forward = *forward; rs.data_to_ack_us = (uint32_t)elapsed; rs.forward_sent_tb = sample.sent_at_us / 100;
                if (rx_valid && !sample.is_retry && link->ack_timing.attempt_id == attempt_id &&
                    peer_rx_bytes == link->peer_rx_paced_bytes && peer_rx_time_us == link->peer_rx_paced_time_us) {
                    rs.rel_tt_us = link->ack_timing.forward_clock_us;
                    rs.rx_point = (struct bbr_rx_point){.bytes=peer_rx_bytes, .time_us=peer_rx_time_us, .tx_serial=link->tx_link_serial};
                }
            }
        }
        uint64_t rx_bytes = 0, rx_us = 0;
        if (rs.interval_us && rx_valid && sample.peer_rx_time_at_send &&
            link->peer_rx_paced_bytes > sample.peer_rx_bytes_at_send &&
            link->peer_rx_paced_time_us > sample.peer_rx_time_at_send) {
            // Обе границы RX включают parity. delivered и acked_bytes остаются подтверждёнными попытками DATA.
            rx_bytes = link->peer_rx_paced_bytes - sample.peer_rx_bytes_at_send;
            rx_us = link->peer_rx_paced_time_us - sample.peer_rx_time_at_send;
            if (rs.forward_sent_tb && rx_bytes <= UINT64_MAX / 1000000 && rx_us >= 1000) {
                uint64_t rate = rx_bytes * 1000000 / rx_us;
                rs.forward_rate = rate > UINT32_MAX ? UINT32_MAX : (uint32_t)rate;
            }
            if (rx_us > UINT32_MAX) rs.interval_us = 0;
            else {
                uint64_t numerator = (uint64_t)rs.delivered * rx_us;
                uint64_t bound = numerator / rx_bytes + !!(numerator % rx_bytes);
                if (bound > UINT32_MAX) rs.interval_us = 0;
                else rs.interval_us = (uint32_t)(bound > send_elapsed ? bound : send_elapsed);
            }
        }
        if (rs.is_native_udp) udp_window_rx_rate(link, &sample, &rs, single, peer_rx_bytes, rx_valid ? peer_rx_time_us : 0, now);
        if (rs.is_native_udp && !rs.forward_rate) {
            if (!forward) rs.forward_rate_reason = "no-forward-section";
            else if (!peer_ack_us) rs.forward_rate_reason = "no-ack-time";
            else if (!rs.forward_sent_tb) rs.forward_rate_reason = "stale-or-invalid-feedback";
            else if (!interval || interval > UINT32_MAX) rs.forward_rate_reason = "no-delivery-interval";
            else if (!rx_valid) rs.forward_rate_reason = peer_rx_bytes || peer_rx_time_us ? "invalid-rx-point" : "no-rx-point";
            else if (!sample.peer_rx_time_at_send) rs.forward_rate_reason = "no-rx-baseline";
            else if (link->peer_rx_paced_bytes <= sample.peer_rx_bytes_at_send) rs.forward_rate_reason = "no-new-rx-bytes";
            else if (link->peer_rx_paced_time_us <= sample.peer_rx_time_at_send) rs.forward_rate_reason = "no-new-rx-time";
            else if (rx_us < 1000) rs.forward_rate_reason = "rx-interval-under-1ms";
            else rs.forward_rate_reason = "rate-out-of-range";
        }
        if (interval > UINT32_MAX || (interval && !rs.interval_us))
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] BW interval unrepresentable path=%u seq=%u attempt=%u local_us=%llu RX=%llu/%llu",
                conn->log_name, link->local_link_id, seq, (unsigned)(uint16_t)attempt_id, (unsigned long long)interval,
                (unsigned long long)rx_bytes, (unsigned long long)rx_us);
        link->last_ack_time_us = now;
        if (sample.sent_at_us > link->first_tx_time_us) link->first_tx_time_us = sample.sent_at_us;
        if (link->adaptive) {
            struct bbr* b = link->bbr;
            b->delivered += rs.acked_line;
            bbr_delivery_observe(b, &rs);
            adaptive_observe_rtt(b, rs.rtt_us, now / 100);
            // Отставшая точка RX не меняет скорость. Индивидуальный RTT нового оригинала при этом достоверен.
            if (link->adaptive->stall_us && link->adaptive->till_probe && sample.sent_at_us >= link->adaptive->stall_us &&
                !sample.is_retry && timing_valid && rtt && rtt != UINT32_MAX) {
                group->recovery_bytes += sample.ll.len;
                if (rtt > group->recovery_rtt_us) group->recovery_rtt_us = rtt;
            }
            adaptive_collect(group, link->adaptive, link, &rs, limited);
        } else if (link->bbr) {
            uint32_t cwnd = link->inflight_lim_bytes, pacing = link->bbr_pacing_rate;
            if (rs.is_native_udp && link->bbr_model_cwnd) {
                cwnd = link->bbr_model_cwnd; pacing = link->bbr_model_pacing;
            }
            uint64_t diag_seq = link->bbr->diag_seq;
            int was_bootstrap = link->bbr->bootstrap_active;
            int had_rtt = link->bbr->min_rtt_us != UINT32_MAX;
            bbr_main(link->bbr, &rs, &cwnd, &pacing, conn->normalizer->frag_size, link->inflight_bytes, limited);
            etcp_tx_apply_bbr_step(link, cwnd, pacing, diag_seq);
            if (was_bootstrap && !had_rtt && link->bbr->min_rtt_us != UINT32_MAX)
                DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] BBR bootstrap RTT path=%u seq=%u RTT_us=%u cwnd=%u/%u pacing_Bps=%u",
                    conn->log_name, link->local_link_id, seq, rtt, link->inflight_lim_bytes, cwnd, link->bbr_pacing_rate);
            if (was_bootstrap && !link->bbr->bootstrap_active)
                DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] BBR bootstrap measured path=%u seq=%u delivered=%u interval_us=%u "
                    "flight_at_send_B=%u app_limited=%u applied_cwnd_B=%u model_cwnd_B=%u pacing_Bps=%u", conn->log_name, link->local_link_id,
                    seq, rs.delivered, rs.interval_us, rs.tx_in_flight, (unsigned)rs.is_app_limited,
                    link->inflight_lim_bytes, cwnd, link->bbr_pacing_rate);
        }
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] ACK seq=%u attempt=%u path=%u RTT_us=%u delay_us=%u sample=%u/%u "
            "clock=%s send_us=%llu ACK_us=%llu RX=%llu/%llu forward_Bps=%u source=%s flight_B=%u applied_cwnd_B=%u pacing_Bps=%u RTO_us=%u",
            conn->log_name, seq, (unsigned)(uint16_t)attempt_id, link->local_link_id,
            rtt, receiver_delay_us, rs.delivered, rs.interval_us, rx_us ? "RX" : "ACK",
            (unsigned long long)send_elapsed, (unsigned long long)ack_elapsed,
            (unsigned long long)rx_bytes, (unsigned long long)rx_us, rs.forward_rate,
            bbr_rx_source_name(&rs), link->inflight_bytes, link->inflight_lim_bytes,
            link->bbr_pacing_rate, etcp_tx_rto_us(link));
        link->acked_bytes += sample.ll.len; link->acked_packets++;
        conn->diagnostic_attempt_acks++;
        link->bbr_lost_bytes_since_ack = 0; link->bbr_loss_sources = 0; link->cwnd_limited = 0;
        etcp_tx_update_rto(link);
    } else DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] old/foreign ACK seq=%u attempt=%u path=%u: logical only",
        conn->log_name, seq, (unsigned)(uint16_t)attempt_id, link->local_link_id);
    uint32_t received = conn->ack_packets_count;
    etcp_ack_recv(conn, seq);
    if (link->adaptive && received != conn->ack_packets_count)
        adaptive_confirm(group, link->adaptive, attempt_id, link->tx_link_serial);
    etcp_conn_wake_sender(conn);
}

static int tx_queue_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint64_t serial, int recovered) {
    if (!(uint16_t)attempt_id || attempt_id != etcp_tx_attempt_id(seq, (uint16_t)attempt_id)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid DATA attempt key=%llu seq=%u", link->etcp->log_name,
            (unsigned long long)attempt_id, seq); return -1;
    }
    struct ACK_PACKET* old = (struct ACK_PACKET*)queue_find_data_by_index(link->ack_q, &attempt_id);
    if (old) {
        if (old->recovered && !recovered) { old->recovered = 0; old->received_at_us = get_time_us(); old->link_serial = serial; }
        return 0;
    }
    struct ACK_PACKET* ack = (struct ACK_PACKET*)queue_entry_new_from_pool(link->etcp->instance->ack_pool);
    if (!ack) { DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate path ACK", link->etcp->log_name); return -1; }
    ack->attempt_id = attempt_id; ack->seq = seq; ack->recovered = recovered;
    ack->group = link->ack_group;
    ack->hold_us = link->ack_hold_us ? link->ack_hold_us : ETCP_ACK_DELAY_US;
    ack->link_serial = serial;
    ack->received_at_us = get_time_us(); ack->ll.len = ETCP_ACK_ENTRY_SIZE;
    if (queue_data_put_with_index(link->ack_q, &ack->ll) < 0) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot index path ACK", link->etcp->log_name); return -1;
    }
    return 0;
}

int etcp_tx_queue_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id) {
    return tx_queue_ack(link, seq, attempt_id, 0, 0);
}

int etcp_tx_queue_data_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint64_t serial) {
    struct ETCP_ACK_REPEAT_RX* rx = link->ack_repeat_rx;
    if (rx && serial >> 32 == link->rx_order.stream && serial <= rx->high && rx->high - serial < REPEAT_HISTORY &&
        rx->slot[(unsigned)serial & (REPEAT_HISTORY - 1)].serial == serial && etcp_ack_repeat_supported(link)) return 0;
    return tx_queue_ack(link, seq, attempt_id, serial, 0);
}

int etcp_tx_queue_rs_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id) {
    int rc = tx_queue_ack(link, seq, attempt_id, 0, 1);
    if (!rc) link->ack_reply_pending = 1;
    return rc;
}
