#include "etcp_rs.h"

#include <string.h>

#include "crypto_pool.h"
#include "etcp.h"
#include "etcp_adaptive.h"
#include "etcp_link_io.h"
#include "etcp_tx.h"
#include "etcp_tx_stats.h"
#include "../../lib/mem.h"
#include "../../lib/reed_solomon.h"

#define RS_RX_GROUPS 16
#define RS_MAX_N (ETCP_RS_MAX_K + ETCP_RS_MAX_R)
#define RS_PROFILE_COUNT 5
#define RS_RESELECT_US 1000000u
#define RS_START_RETRY_US 100000u // При отсутствии защиты проверяем свежие потери не чаще 10 раз в секунду.
#ifdef ETCP_MULTIPATH_TEST
void (*etcp_rs_test_report)(const struct ETCP_LINK*, uint64_t, unsigned, unsigned, unsigned);
unsigned etcp_rs_test_target_us = ETCP_RS_REPAIR_TARGET_US;
unsigned etcp_rs_test_cover_percent = ETCP_RS_COVER_PERCENT;
#define RS_TARGET_US etcp_rs_test_target_us
#define RS_COVER_PERCENT etcp_rs_test_cover_percent
#else
#define RS_TARGET_US ETCP_RS_REPAIR_TARGET_US
#define RS_COVER_PERCENT ETCP_RS_COVER_PERCENT
#endif
#define RS_CLEAN_WINDOWS 16u // 2048 последовательных физических DATA при штатном размере окна.
#define RS_DATA_WORDS ((ETCP_RS_MAX_K + 63) / 64)
#define RS_FB_WAYS 4u
#define RS_FB_BUCKET_BITS 9u
#define RS_FB_SLOTS ((1u << RS_FB_BUCKET_BITS) * RS_FB_WAYS)
#define RS_FB_BATCH 32u
#define RS_FB_TICK_US 20000u
#define RS_FB_OUT_TTL_US 1000000u
#define RS_FB_RETRIES 4u
#define RS_FB_HEADER 3u
#define RS_PARITY_BYTES ((ETCP_RS_MAX_R + 7) / 8)
#define RS_PARITY_WORDS ((ETCP_RS_MAX_R + 63) / 64)
#define RS_FB_REPORT (12u + RS_PARITY_BYTES)
#define RS_LEGACY_CAP_PM 400u
#define RS_R_UNKNOWN 255u
#define RS_ADAPT_QUIET 100000u
#define RS_ADAPT_TRIAL 128u
#define RS_ADAPT_FAST_WINDOW 256u
#define RS_ADAPT_RETRIAL_GAP 1024u
#if ETCP_RS_MAX_R > 80 || RS_MAX_N > RS_MAX_BLOCKS || ETCP_RS_MAX_K != (ETCP_RS_MIN_K << (RS_PROFILE_COUNT - 1))
#error "RS profile exceeds its bitmaps, profile count or codec limits"
#endif

struct rs_tx_group {
    uint64_t base, deadline;
    struct rs_codec* codec;
    uint8_t* parity;
    uint16_t size;
    uint8_t k, r, next;
};

struct rs_rx_group {
    uint64_t base, deadline;
    uint64_t data_seen[RS_DATA_WORDS], recovered[RS_DATA_WORDS], parity_seen[RS_PARITY_WORDS];
    uint8_t* symbols[RS_MAX_N];
    uint16_t size;
    uint8_t n, r, count, data_count, finished, decoding;
};

enum rs_report_state { RS_REPORT_SEEN, RS_REPORT_EMPTY, RS_REPORT_UNKNOWN };

struct rs_report {
    uint64_t base, parity[RS_PARITY_WORDS];
    uint8_t k, r, missing, state;
};

struct rs_observed {
    struct rs_report result;
    uint64_t data[RS_DATA_WORDS], due, deadline; // До истечения срока RX недостаток символов ещё не окончателен.
    uint8_t frozen;
};

struct rs_sent {
    uint64_t base, due;
    uint64_t sent_us; // Время отправки последнего символа. Повтор запроса меняет только due.
    uint8_t failed; // Уже обработанный исход. Нужен для неупорядоченных RS_REPORT.
    uint8_t k, r, count, tries, error;
};

struct rs_feedback_rx {
    struct rs_observed table[RS_FB_SLOTS];
    struct rs_report out[RS_FB_BATCH];
    uint64_t floor;
    unsigned scan, pending, count;
};

struct rs_feedback_tx {
    struct rs_sent table[RS_FB_SLOTS];
    uint64_t out[RS_FB_BATCH];
    unsigned scan, pending, count;
};

struct rs_adaptation {
    uint32_t quiet[ETCP_RS_MAX_R - ETCP_RS_ADAPT_MIN_R], rng;
    uint16_t trial, retry_gap, recent_failure;
    uint8_t target;
};

struct etcp_rs_link {
    struct rs_codec *codec, *probe_codec;
    struct etcp_rs_profile profile;
    struct etcp_rs_diag diag;
    struct rs_tx_group tx;
    struct rs_rx_group rx[RS_RX_GROUPS];
    struct rs_feedback_rx* feedback_rx;
    struct rs_feedback_tx* feedback_tx;
    struct rs_adaptation adapt;
    void* feedback_timer;
    uint64_t feedback_ready;
    void* timer;
    uint64_t timer_due, next_choice, rx_floor;
    uint32_t rx_stream, rx_lifetime;
    uint8_t choosing, choice_stale, probe_r, adapt_ceiling; // choice_stale — кодирование остановлено во время подбора.
    uint64_t history_since_us; // Для выбора защиты берём LOSS_REPORT, полученные после последней паузы.
    uint64_t policy_after_base; // Старые отчёты остаются в статистике, но не влияют на новый режим.
};

static unsigned rs_read16(const uint8_t* p) { return p[0] | (unsigned)p[1] << 8; }
static uint64_t rs_read_le(const uint8_t* p, unsigned size) {
    uint64_t value = 0;
    for (unsigned i = 0; i < size; i++) value |= (uint64_t)p[i] << (8 * i);
    return value;
}
static void rs_write_le(uint8_t* p, uint64_t value, unsigned size) {
    for (unsigned i = 0; i < size; i++) p[i] = (uint8_t)(value >> (i * 8));
}

int etcp_rs_supported(const struct ETCP_LINK* link) { return link && link->conn && !link->is_tcp && !link->conn->is_tcp; }

struct etcp_rs_profile etcp_rs_get_profile(const struct ETCP_LINK* link) {
    return link && link->rs ? link->rs->profile : (struct etcp_rs_profile){0};
}

struct etcp_rs_diag etcp_rs_get_diag(const struct ETCP_LINK* link) {
    return link && link->rs ? link->rs->diag : (struct etcp_rs_diag){0};
}

struct etcp_rs_snapshot etcp_rs_tx_snapshot(const struct ETCP_CONN* conn, uint64_t now_us) {
    struct etcp_rs_snapshot s = {.sent = conn->rs_traffic, .queued = etcp_tx_queued(conn),
        .reset_id = conn->reset_id, .peer_reset_id = conn->peer_reset_id};
    for (const struct ll_entry* e = conn->input_send_q->head; e; e = e->next)
        if (((const struct INFLIGHT_PACKET*)e)->send_count) s.retry_queued += e->len;
    s.queued -= s.retry_queued;
    int complete = 1;
    for (const struct ETCP_LINK* l = conn->links; l; l = l->next) {
        if (!l->initialized || !l->link_status || l->closing) continue;
        if (!etcp_rs_supported(l)) { complete = 0; continue; }
        // STARTUP может ещё не иметь safe_rate. Обратная связь о прямой очереди доступна независимо от неё.
        const struct bbr_forward_sample* q = &l->forward_feedback;
        if (l->forward_feedback_us && now_us >= l->forward_feedback_us && now_us - l->forward_feedback_us <= 100000 &&
            (q->marks & (BBR_FWD_VALID | BBR_FWD_QUEUE | BBR_FWD_NOISY | BBR_FWD_DRAINED)) == (BBR_FWD_VALID | BBR_FWD_QUEUE) &&
            q->multiple_data && q->delay_us > s.forward.delay_us) {
            s.forward = (struct etcp_forward_queue){.path_id = l->diagnostic_id, .epoch = l->timeline.epoch,
                .ack_us = l->forward_feedback_ack_us, .delay_us = q->delay_us, .jitter_us = q->jitter_us};
        }
        if (!l->bbr || !l->bbr->udp.safe_rate || !l->last_ack_time_us ||
            now_us < l->last_ack_time_us || now_us - l->last_ack_time_us > 1000000) complete = 0;
        else s.safe_Bps += l->bbr->udp.safe_rate;
    }
    if (!complete) s.safe_Bps = 0;
    return s;
}

static uint32_t rs_rtt_us(const struct ETCP_LINK* link) {
    uint32_t stamp = (uint32_t)link->rtt_last * 100;
    return link->data_rtt_us > stamp ? link->data_rtt_us : stamp;
}

/* Для политики берём SRTT DATA; keepalive заполняет только отсутствие замеров. */
static uint32_t rs_profile_rtt_us(const struct ETCP_LINK* link) {
    return link->data_rtt_us ? link->data_rtt_us : (uint32_t)link->rtt_last * 100;
}

unsigned etcp_rs_redundancy_per_mille(uint32_t rtt_us) {
    if (rtt_us < ETCP_RS_MIN_RTT_US) return 0;
    // От одного символа на K=32 при 8 мс плавно до прежних 5% при 15 мс.
    if (rtt_us < 15000) return 32 + (rtt_us - ETCP_RS_MIN_RTT_US) * 18 / (15000 - ETCP_RS_MIN_RTT_US);
    if (rtt_us <= 27000) return 50;
    if (rtt_us < 33000) return 50 + (rtt_us - 27000) * 100 / 6000;
    if (rtt_us <= 55000) return 150;
    if (rtt_us < 65000) return 150 + (rtt_us - 55000) * 250 / 10000;
    return RS_LEGACY_CAP_PM;
}

static unsigned rs_max_k(uint32_t rtt_us) { return rtt_us >= 60000 ? ETCP_RS_MAX_K : ETCP_RS_MAX_K / 2; }

static unsigned rs_policy_cap(uint32_t rtt, struct etcp_rs_limits limits) {
    unsigned cap = etcp_rs_redundancy_per_mille(rtt);
    const unsigned chosen = limits.parity8 * 125u;
    if (chosen > RS_LEGACY_CAP_PM && rtt > 55000)
        return rtt >= 65000 ? chosen : 150 + (rtt - 55000) * (chosen - 150) / 10000;
    return cap < chosen ? cap : chosen;
}

static unsigned rs_policy_k(uint32_t rtt, struct etcp_rs_limits limits) {
    const unsigned k = rs_max_k(rtt);
    return limits.max_k < k ? limits.max_k : k;
}

unsigned etcp_rs_parity_limit(uint32_t rtt, struct etcp_rs_limits limits, unsigned k) {
    if (k < ETCP_RS_MIN_K || k > rs_policy_k(rtt, limits) || (k & (k - 1))) return 0;
    return k * rs_policy_cap(rtt, limits) / 1000;
}

static int rs_profile_allowed(struct etcp_rs_profile profile, uint32_t rtt, struct etcp_rs_limits limits) {
    return !profile.k || (profile.r && profile.r <= etcp_rs_parity_limit(rtt, limits, profile.k));
}

uint32_t etcp_rs_budget_us(const struct ETCP_LINK* link) {
    uint64_t budget = (uint64_t)etcp_tx_base_rto_us(link) + rs_rtt_us(link);
    return budget > 300000 ? 300000 : (uint32_t)budget;
}

// Прогноз для ещё не собранного символа. Фактический расход даёт шейпер после упаковки.
static unsigned rs_line_cost(const struct ETCP_LINK* link, unsigned symbol) {
    return etcp_ethernet_line_bytes(etcp_link_network_overhead(link) + SC_ENCRYPT_OVERHEAD +
        ETCP_ACK_BASE_SIZE + ETCP_RS_HEADER_SIZE + symbol);
}

static uint32_t rs_slot_us(const struct ETCP_LINK* link) {
    uint32_t slot = link->rs_slot_us;
    if (link->bbr_pacing_rate && link->etcp->normalizer) {
        uint64_t paced = ((uint64_t)rs_line_cost(link, link->etcp->normalizer->frag_size + ETCP_RS_SYMBOL_HEADER_SIZE) * 1000000 +
            link->bbr_pacing_rate - 1) / link->bbr_pacing_rate;
        if (paced > slot) slot = paced > UINT32_MAX ? UINT32_MAX : (uint32_t)paced;
    }
    return slot;
}

/* R/(K+R) — доля интервалов для полных проверочных секций. Распределяем бюджет по темпу
 * активных путей. Реальный расход ограничен общим сроком допуска следующего блока на conn. */
static unsigned rs_budget_cap(const struct ETCP_LINK* link, uint64_t now) {
    const struct ETCP_CONN* conn = link->etcp;
    if (!conn->rs_budget.limited) return ETCP_RS_WIRE_CAP_PER_MILLE;
    uint64_t rate = conn->rs_budget.parity_Bps;
    if (!rate || !conn->normalizer) return 0;
    uint64_t full = 0;
    unsigned size = conn->normalizer->frag_size + ETCP_RS_SYMBOL_HEADER_SIZE;
    for (const struct ETCP_LINK* l = conn->links; l; l = l->next) {
        if (l != link && (!etcp_rs_supported(l) || !l->initialized || !l->link_status || l->closing ||
            !l->rs_last_symbol_us || now - l->rs_last_symbol_us > 1000000)) continue;
        uint32_t slot = rs_slot_us(l);
        if (slot) full += (uint64_t)rs_line_cost(l, size) * 1000000 / slot;
    }
    if (full <= rate) return ETCP_RS_WIRE_CAP_PER_MILLE;
    uint64_t cap = rate * 1000 / (full - rate);
    return cap < ETCP_RS_WIRE_CAP_PER_MILLE ? (unsigned)cap : ETCP_RS_WIRE_CAP_PER_MILLE;
}

struct rs_curve {
    uint32_t covered[ETCP_RS_MAX_R + 1], timely[ETCP_RS_MAX_R + 1];
    uint64_t wait[ETCP_RS_MAX_R + 1]; // Суммарное число интервалов до последнего нужного символа.
    unsigned k, r_max;
};

struct rs_prefix {
    uint32_t lost; // Число потерь до позиции.
    uint64_t sum;  // Сумма позиций потерь. Позволяет считать ожидание для всего интервала за один шаг.
};

/* Один и тот же целевой интервал для всех K: каждый его DATA учитывается ровно K раз,
 * для всех позиций внутри DATA-части пачки. На концах оставляем место для полного блока. */
static void rs_measure_curves(const uint8_t* tape, const struct rs_prefix* prefix, size_t length, unsigned target_slots,
                            struct rs_curve* curves, unsigned count, uint32_t* targets, uint32_t* lost) {
    unsigned margin_before = curves[count - 1].k - 1;
    unsigned margin_after = curves[count - 1].k + curves[count - 1].r_max - 1;
    *targets = *lost = 0;
    for (unsigned j = 0; j < count; j++) {
        struct rs_curve* c = &curves[j];
        *c = (struct rs_curve){.k = c->k, .r_max = c->r_max};
    }
    for (size_t end = 0; end < length;) {
        if (tape[end] == 2) { end++; continue; }
        size_t begin = end++;
        while (end < length && tape[end] != 2) end++;
        if (end - begin <= margin_before + margin_after) continue;
        size_t first = begin + margin_before, last = end - margin_after;
        unsigned misses = prefix[last].lost - prefix[first].lost;
        *targets += last - first; *lost += misses;
        if (!misses) continue;
        for (unsigned j = 0; j < count; j++) {
            struct rs_curve* curve = &curves[j];
            unsigned k = curve->k, r_max = curve->r_max;
            for (size_t pos = first - (k - 1); pos < last; pos++) {
                size_t a = pos > first ? pos : first, b = pos + k < last ? pos + k : last;
                unsigned weight = prefix[b].lost - prefix[a].lost;
                if (!weight || prefix[pos + k + r_max].lost - prefix[pos].lost > r_max) continue;
                unsigned low = prefix[pos + k].lost - prefix[pos].lost, high = r_max;
                while (low < high) {
                    unsigned r = (low + high) / 2;
                    if (prefix[pos + k + r].lost - prefix[pos].lost <= r) high = r;
                    else low = r + 1;
                }
                // low учитывает и пропуски parity. Все пропущенные DATA восстанавливаются
                // на одном символе finish. Для позиции i ожидание равно (finish - i) * slot.
                size_t finish = pos + k + low - 1;
                size_t from = finish - a > target_slots ? finish - target_slots : a;
                curve->covered[low] += weight;
                curve->wait[low] += (uint64_t)finish * weight - (prefix[b].sum - prefix[a].sum);
                if (from < b) curve->timely[low] += prefix[b].lost - prefix[from].lost;
            }
        }
    }
    for (unsigned j = 0; j < count; j++) {
        struct rs_curve* curve = &curves[j];
        for (unsigned r = 1; r <= curve->r_max; r++) {
            curve->covered[r] += curve->covered[r - 1];
            curve->timely[r] += curve->timely[r - 1];
            curve->wait[r] += curve->wait[r - 1];
        }
    }
}

/* Сначала находим лучшее своевременное покрытие среди экономически оправданных профилей.
 * Число фаз пропорционально K, приводим их к единому знаменателю. Затем минимизируем расход R/K. */
static struct etcp_rs_profile rs_pick(const struct rs_curve* curves, unsigned len, unsigned targets, unsigned misses,
                                      unsigned slot_us, unsigned wide_r) {
    struct etcp_rs_profile best = {0};
    uint64_t peak = 0;
    for (int select = 0; select < 2; select++) for (unsigned j = 0; j < len; j++) {
        const struct rs_curve* curve = &curves[j];
        unsigned start = curve->k == ETCP_RS_ADAPT_K ? ETCP_RS_ADAPT_MIN_R : 1;
        for (unsigned r = start; r <= curve->r_max; r++) {
            if (!curve->timely[r] || (uint64_t)ETCP_RS_REPAIR_PRICE * curve->covered[r] <= (uint64_t)targets * r) continue;
            uint64_t score = (uint64_t)curve->timely[r] * (ETCP_RS_MAX_K / curve->k);
            if (!select) { if (score > peak) peak = score; continue; }
            if (100 * score < RS_COVER_PERCENT * peak || (best.k && r * best.k >= best.r * curve->k)) continue;
            unsigned maximum = curve->covered[curve->r_max], base_r = 1;
            while (100ULL * curve->covered[base_r] < 95ULL * maximum) base_r++;
            if (curve->k == ETCP_RS_ADAPT_K && r < wide_r) r = wide_r < curve->r_max ? wide_r : curve->r_max;
            best = (struct etcp_rs_profile){.k = curve->k, .r = r, .base_r = base_r,
                .timely = curve->timely[r], .wait_us = curve->wait[r] * slot_us / curve->covered[r],
                .covered = curve->covered[r], .eligible = misses * curve->k, .impossible = misses * curve->k - maximum};
            break;
        }
    }
    return best;
}

static int rs_choose_for_k(const struct ETCP_LOSS_SAMPLE* samples, unsigned count, uint32_t slot_us, uint32_t budget_us,
                           unsigned max_k, unsigned cap_pm, unsigned min_losses, unsigned wide_r, struct etcp_rs_profile* profile) {
    if (!profile || (!samples && count) || count > ETCP_LOSS_HISTORY_SIZE) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "RS profile: invalid sample count=%u", count); return -1;
    }
    *profile = (struct etcp_rs_profile){0};
    if (!cap_pm || !count || !slot_us || budget_us / slot_us < ETCP_RS_MIN_K) return 0;
    size_t capacity = (size_t)count * (ETCP_LOSS_WINDOW_PACKETS + 1);
    uint8_t* tape = u_malloc(capacity);
    struct rs_prefix* prefix = u_malloc((capacity + 1) * sizeof(*prefix));
    if (!tape || !prefix) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "RS profile: cannot allocate replay for %u reports", count);
        u_free(tape); u_free(prefix); return -1;
    }
    size_t length = 0;
    uint64_t previous = 0;
    for (unsigned i = 0; i < count; i++) {
        if (i && samples[i].end_serial != previous + ETCP_LOSS_WINDOW_PACKETS) {
            tape[length++] = 2;
        }
        previous = samples[i].end_serial;
        for (unsigned j = 0; j < ETCP_LOSS_WINDOW_PACKETS; j++) tape[length++] = (samples[i].mask[j / 8] >> (j % 8)) & 1;
    }
    prefix[0] = (struct rs_prefix){0};
    for (size_t i = 0; i < length; i++) {
        prefix[i + 1] = prefix[i];
        if (tape[i] == 1) { prefix[i + 1].lost++; prefix[i + 1].sum += i; }
    }
    if (prefix[length].lost >= min_losses) {
        struct rs_curve curves[RS_PROFILE_COUNT] = {0};
        unsigned slots = budget_us / slot_us, valid = 0;
        for (unsigned k = ETCP_RS_MIN_K; k <= max_k && k <= slots; k *= 2) {
            unsigned cap = k * cap_pm / 1000, slots_left = slots - (k - 1);
            if (cap) curves[valid++] = (struct rs_curve){.k = k, .r_max = cap < slots_left ? cap : slots_left};
        }
        while (valid) {
            uint32_t targets, lost;
            rs_measure_curves(tape, prefix, length, RS_TARGET_US / slot_us, curves, valid, &targets, &lost);
            if (lost >= min_losses) { *profile = rs_pick(curves, valid, targets, lost, slot_us, wide_r); break; }
            valid--;
        }
    }
    u_free(tape); u_free(prefix);
    return 0;
}

int etcp_rs_choose(const struct ETCP_LOSS_SAMPLE* samples, unsigned count, uint32_t rtt_us, uint32_t slot_us, uint32_t budget_us,
                   struct etcp_rs_profile* profile) {
    return rs_choose_for_k(samples, count, slot_us, budget_us, rs_max_k(rtt_us), etcp_rs_redundancy_per_mille(rtt_us), 16, 0, profile);
}

static struct etcp_rs_link* rs_link(struct ETCP_LINK* link) {
    if (!link->rs) {
        link->rs = u_calloc(1, sizeof(*link->rs));
        if (!link->rs) DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate RS link path=%u", link->etcp->log_name, link->local_link_id);
    }
    return link->rs;
}

#ifdef ETCP_MULTIPATH_TEST
int etcp_rs_test_fixed(struct ETCP_LINK* link, unsigned r) {
    struct etcp_rs_link* rs = rs_link(link);
    if (!rs || !r || r > 12 || rs->codec || rs->tx.base || rs->choosing ||
        rs_init(&rs->codec, 32 + r, r, PACKET_DATA_SIZE + RS_HEADER_SIZE)) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "Cannot start fixed RS test path=%u K=32 R=%u", link->local_link_id, r);
        return -1;
    }
    rs->profile = (struct etcp_rs_profile){.k=32, .r=r};
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "Fixed RS test path=%u K=32 R=%u", link->local_link_id, r);
    return 0;
}
#endif

static unsigned rs_feedback_bucket(uint64_t base) {
    uint32_t n = (uint32_t)base;
    return (((n ^ (n >> 12)) * UINT32_C(0x9e3779b1)) >> (32 - RS_FB_BUCKET_BITS)) * RS_FB_WAYS;
}

static void rs_feedback_tick(void* arg);

static void rs_feedback_arm(struct ETCP_LINK* link) {
    struct etcp_rs_link* rs = link->rs;
    if (rs->feedback_timer) return;
    rs->feedback_timer = uasync_set_timeout(link->etcp->instance->ua, RS_FB_TICK_US / 100, link, rs_feedback_tick, "etcp_rs_report");
    if (!rs->feedback_timer) DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] cannot schedule RS_REPORT path=%u",
        link->etcp->log_name, link->local_link_id);
}

static struct rs_observed* rs_observe(struct ETCP_LINK* link, uint64_t base) {
    struct etcp_rs_link* rs = link->rs;
    if (!rs->feedback_rx) {
        rs->feedback_rx = u_calloc(1, sizeof(*rs->feedback_rx));
        if (!rs->feedback_rx) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate RS_REPORT RX path=%u", link->etcp->log_name, link->local_link_id);
            return NULL;
        }
    }
    struct rs_feedback_rx* fb = rs->feedback_rx;
    struct rs_observed* bucket = fb->table + rs_feedback_bucket(base);
    struct rs_observed* oldest = bucket;
    for (unsigned i = 0; i < RS_FB_WAYS; i++) {
        if (bucket[i].result.base == base) return &bucket[i];
        if (bucket[i].result.base < oldest->result.base) oldest = &bucket[i];
    }
    // Уже вытесненный диапазон нельзя подтвердить как пустой. Не вытесняем новые записи старым запросом.
    if (base <= fb->floor || base <= link->rs_feedback_rx_incomplete || (oldest->result.base && base < oldest->result.base)) return NULL;
    if (oldest->result.base) {
        if (oldest->result.base > fb->floor) fb->floor = oldest->result.base;
        if (oldest->due) {
            fb->pending--;
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] RS_REPORT RX request evicted path=%u base=%llu",
                link->etcp->log_name, link->local_link_id, (unsigned long long)oldest->result.base);
        }
    }
    *oldest = (struct rs_observed){.result.base = base};
    return oldest;
}

void etcp_rs_note_symbol(struct ETCP_LINK* link, const struct etcp_rs_block* block) {
    struct etcp_rs_link* rs = rs_link(link);
    struct rs_observed* obs = rs ? rs_observe(link, block->base) : NULL;
    if ((!rs || !rs->feedback_rx) && block->base > link->rs_feedback_rx_incomplete) link->rs_feedback_rx_incomplete = block->base;
    if (!obs || obs->frozen) return;
    if (!obs->result.k) obs->deadline = get_time_us() + ETCP_RS_RX_TTL_US;
    if (get_time_us() >= obs->deadline) return;
    unsigned k = block->n - block->r;
    if (obs->result.k && (obs->result.k != k || obs->result.r != block->r)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] RS_REPORT inconsistent RX profile path=%u base=%llu K=%u R=%u",
            link->etcp->log_name, link->local_link_id, (unsigned long long)block->base, k, block->r);
        return;
    }
    obs->result.k = k; obs->result.r = block->r;
    if (block->index < k) obs->data[block->index / 64] |= UINT64_C(1) << (block->index % 64);
    else obs->result.parity[(block->index - k) / 64] |= UINT64_C(1) << ((block->index - k) % 64);
}

static void rs_feedback_unknown(struct ETCP_LINK* link, const struct rs_sent* group, const char* cause) {
    link->rs->diag.unknown++;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS_REPORT unknown path=%u base=%llu K=%u R=%u cause=%s",
        link->etcp->log_name, link->local_link_id, (unsigned long long)group->base, group->k, group->r, cause);
}

void etcp_rs_wire_result(struct ETCP_LINK* link, struct etcp_rs_wire_tag tag, int error) {
    struct etcp_rs_link* rs = link->rs;
    if (!rs || tag.base >> 32 != link->tx_link_serial >> 32) return;
    if (error) rs->diag.tx_wire_failed++;
    if (!rs->feedback_tx) {
        rs->feedback_tx = u_calloc(1, sizeof(*rs->feedback_tx));
        if (!rs->feedback_tx) {
            DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate RS_REPORT TX path=%u", link->etcp->log_name, link->local_link_id);
            return;
        }
    }
    struct rs_feedback_tx* fb = rs->feedback_tx;
    struct rs_sent* bucket = fb->table + rs_feedback_bucket(tag.base);
    struct rs_sent* group = bucket;
    for (unsigned i = 0; i < RS_FB_WAYS; i++) {
        if (bucket[i].base == tag.base) { group = &bucket[i]; break; }
        if (bucket[i].base < group->base) group = &bucket[i];
    }
    if (group->base != tag.base) {
        if (group->due) { fb->pending--; rs_feedback_unknown(link, group, "TX ledger evicted"); }
        *group = (struct rs_sent){.base = tag.base, .k = tag.n - tag.r, .r = tag.r};
    }
    if (error) group->error = 1;
    if (++group->count == tag.n && !group->error) {
        group->due = get_time_us(); fb->pending++;
        group->sent_us = group->due;
        rs->diag.tx_complete++;
        rs_feedback_arm(link);
    }
}

static unsigned rs_popcount(uint64_t bits) {
    unsigned count = 0;
    while (bits) { bits &= bits - 1; count++; }
    return count;
}

static void rs_feedback_tick(void* arg) {
    struct ETCP_LINK* link = arg;
    struct etcp_rs_link* rs = link->rs;
    struct rs_feedback_tx* tx = rs->feedback_tx;
    struct rs_feedback_rx* rx = rs->feedback_rx;
    uint64_t now = get_time_us();
    rs->feedback_timer = NULL;
    if (rs->feedback_ready && now - rs->feedback_ready >= RS_FB_OUT_TTL_US) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS_REPORT stale output path=%u queries=%u reports=%u",
            link->etcp->log_name, link->local_link_id, tx ? tx->count : 0, rx ? rx->count : 0);
        if (tx) tx->count = 0;
        if (rx) rx->count = 0;
        rs->feedback_ready = 0;
    }
    if (tx && tx->pending && tx->count < RS_FB_BATCH) {
        uint64_t retry = 2ULL * rs_rtt_us(link) + 100000;
        for (unsigned n = 0; n < RS_FB_SLOTS && tx->count < RS_FB_BATCH; n++) {
            struct rs_sent* group = &tx->table[tx->scan++ % RS_FB_SLOTS];
            if (!group->due || now < group->due) continue;
            if (group->tries == RS_FB_RETRIES) {
                group->due = 0; tx->pending--; rs_feedback_unknown(link, group, "no reply");
                continue;
            }
            tx->out[tx->count++] = group->base;
            group->tries++; group->due = now + retry;
        }
    }
    if (rx && rx->pending && rx->count < RS_FB_BATCH) {
        for (unsigned n = 0; n < RS_FB_SLOTS && rx->count < RS_FB_BATCH; n++) {
            struct rs_observed* obs = &rx->table[rx->scan++ % RS_FB_SLOTS];
            if (!obs->due || now < obs->due) continue;
            if (!obs->frozen) {
                struct rs_report* report = &obs->result;
                unsigned received = rs_popcount(obs->data[0]) + rs_popcount(obs->data[1]);
                unsigned parity = rs_popcount(report->parity[0]) + rs_popcount(report->parity[1]);
                if (now < obs->deadline && (!report->k || received + parity < report->k)) {
                    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "RS_REPORT waiting base=%llu DATA=%u parity=%u K=%u",
                        (unsigned long long)report->base, received, parity, report->k);
                    continue;
                }
                if (!report->k) report->state = RS_REPORT_EMPTY;
                else report->missing = report->k - received;
                obs->frozen = 1;
            }
            rx->out[rx->count++] = obs->result;
            obs->due = 0; rx->pending--;
        }
    }
    if ((tx && (tx->pending || tx->count)) || (rx && (rx->pending || rx->count))) rs_feedback_arm(link);
    if ((tx && tx->count) || (rx && rx->count)) {
        if (!rs->feedback_ready) rs->feedback_ready = now;
        etcp_conn_wake_sender(link->etcp);
    }
}

int etcp_rs_feedback_pending(const struct ETCP_LINK* link, uint64_t now, int overdue) {
    const struct etcp_rs_link* rs = link->rs;
    return rs && rs->feedback_ready && (!overdue || now - rs->feedback_ready >= RS_FB_TICK_US);
}

unsigned etcp_rs_feedback_write(const struct ETCP_LINK* link, uint8_t* data, unsigned room) {
    const struct etcp_rs_link* rs = link->rs;
    if (!rs || !rs->feedback_ready || room < RS_FB_HEADER + 8) return 0;
    const struct rs_feedback_rx* rx = rs->feedback_rx;
    const struct rs_feedback_tx* tx = rs->feedback_tx;
    unsigned q = 0, r = 0;
    unsigned pos = RS_FB_HEADER;
    // Не вытесняем все запросы пачкой ответов при двустороннем потоке.
    if (tx && tx->count && pos + 8 <= room) {
        rs_write_le(data + pos, tx->out[q++], 8); pos += 8;
    }
    if (rx) r = (room - pos) / RS_FB_REPORT < rx->count ? (room - pos) / RS_FB_REPORT : rx->count;
    unsigned query_room = room - r * RS_FB_REPORT;
    while (tx && q < tx->count && pos + 8 <= query_room) {
        rs_write_le(data + pos, tx->out[q++], 8); pos += 8;
    }
    for (unsigned i = 0; i < r; i++, pos += RS_FB_REPORT) {
        const struct rs_report* a = &rx->out[i];
        rs_write_le(data + pos, a->base, 8);
        data[pos + 8] = a->k; data[pos + 9] = a->r; data[pos + 10] = a->missing; data[pos + 11] = a->state;
        rs_write_le(data + pos + 12, a->parity[0], 8);
        rs_write_le(data + pos + 20, a->parity[1], RS_PARITY_BYTES - 8);
    }
    if (!q && !r) return 0;
    data[0] = ETCP_SECTION_RS_REPORT; data[1] = q; data[2] = r;
    return pos;
}

void etcp_rs_feedback_commit(struct ETCP_LINK* link, const uint8_t* data) {
    struct etcp_rs_link* rs = link->rs;
    struct rs_feedback_tx* tx = rs ? rs->feedback_tx : NULL;
    struct rs_feedback_rx* rx = rs ? rs->feedback_rx : NULL;
    unsigned q = data[1], r = data[2];
    if ((q && (!tx || q > tx->count)) || (r && (!rx || r > rx->count))) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] invalid local RS_REPORT commit path=%u q=%u r=%u",
            link->etcp->log_name, link->local_link_id, q, r);
        return;
    }
    if (q) { tx->count -= q; memmove(tx->out, tx->out + q, tx->count * sizeof(tx->out[0])); }
    if (r) { rx->count -= r; memmove(rx->out, rx->out + r, rx->count * sizeof(rx->out[0])); }
    rs->diag.feedback_bytes += RS_FB_HEADER + 8 * q + RS_FB_REPORT * r;
    if ((!tx || !tx->count) && (!rx || !rx->count)) rs->feedback_ready = 0;
}

unsigned etcp_rs_feedback_size(const uint8_t* data, unsigned len) {
    if (len < RS_FB_HEADER || (!data[1] && !data[2]) || data[1] > RS_FB_BATCH || data[2] > RS_FB_BATCH) return 0;
    unsigned size = RS_FB_HEADER + 8 * data[1] + RS_FB_REPORT * data[2];
    return size <= len ? size : 0;
}

static void rs_feedback_query(struct ETCP_LINK* link, uint64_t base, uint64_t now) {
    uint32_t stream = (uint32_t)(base >> 32);
    if (!(base >> 40) || !(uint32_t)base || !link->remote_link_id || (uint8_t)stream != link->remote_link_id) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid RS_REPORT query path=%u base=%llu",
            link->etcp->log_name, link->local_link_id, (unsigned long long)base);
        return;
    }
    struct etcp_rs_link* rs = rs_link(link);
    if (!rs) return;
    struct rs_observed* obs = stream < link->rx_order.stream ? NULL : rs_observe(link, base);
    struct rs_feedback_rx* fb = rs->feedback_rx;
    if (!obs) {
        if (fb && fb->count < RS_FB_BATCH) {
            fb->out[fb->count++] = (struct rs_report){.base = base, .state = RS_REPORT_UNKNOWN};
            rs_feedback_arm(link);
        }
        return;
    }
    if (!obs->due) {
        if (!obs->deadline) obs->deadline = now + ETCP_RS_RX_TTL_US;
        obs->due = obs->frozen ? now : now + rs_rtt_us(link) / 4 + 4000;
        fb->pending++; rs_feedback_arm(link);
    }
}

static unsigned rs_required(unsigned missing, const uint64_t parity[RS_PARITY_WORDS]) {
    if (!missing) return 0;
    for (unsigned i = 0; i < ETCP_RS_MAX_R; i++)
        if ((parity[i / 64] & (UINT64_C(1) << (i % 64))) && !--missing) return i + 1;
    return RS_R_UNKNOWN;
}

static int rs_parity_outside(const uint64_t parity[RS_PARITY_WORDS], unsigned r) {
    if (r >= 64) return parity[1] >> (r - 64) != 0;
    return parity[1] || (parity[0] >> r);
}

static void rs_reconsider(struct ETCP_LINK* link, unsigned sent_r, unsigned needed) {
    struct etcp_rs_link* rs = link->rs;
    struct rs_adaptation* a = &rs->adapt;
    const unsigned ceiling = rs->adapt_ceiling ? rs->adapt_ceiling : ETCP_RS_ADAPT_MAX_R;
    if (sent_r > ceiling) return;
    if (!a->target) a->target = ETCP_RS_ADAPT_MIN_R;
    unsigned old = a->trial ? ceiling : a->target;
    if (needed != RS_R_UNKNOWN && needed > a->target) a->target = needed;
    for (unsigned i = 0; i + ETCP_RS_ADAPT_MIN_R < ceiling; i++) {
        unsigned r = ETCP_RS_ADAPT_MIN_R + i;
        if (sent_r <= r || (needed == RS_R_UNKNOWN && sent_r != ceiling)) continue;
        if (needed != RS_R_UNKNOWN && needed > r) a->quiet[i] = 0;
        else if (a->quiet[i] < RS_ADAPT_QUIET) a->quiet[i]++;
    }
    if (a->trial && sent_r == ceiling && rs->profile.r == ceiling && !--a->trial)
        a->retry_gap = RS_ADAPT_RETRIAL_GAP;
    if (!a->trial && rs->profile.r == sent_r && sent_r == a->target && sent_r < ceiling) {
        if (a->retry_gap) a->retry_gap--;
        else if (needed == RS_R_UNKNOWN) {
            if (a->recent_failure) a->trial = RS_ADAPT_TRIAL;
            else a->recent_failure = RS_ADAPT_FAST_WINDOW;
        } else if (a->recent_failure) a->recent_failure--;
    }
    if (!a->trial && a->target > ETCP_RS_ADAPT_MIN_R && a->quiet[a->target - ETCP_RS_ADAPT_MIN_R - 1] >= RS_ADAPT_QUIET) {
        a->target--;
        if (a->target > ETCP_RS_ADAPT_MIN_R) a->quiet[a->target - ETCP_RS_ADAPT_MIN_R - 1] = 0;
    }
    unsigned desired = a->trial ? ceiling : a->target;
    if (old && old != desired) {
        a->recent_failure = 0;
        DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[%s] RS adaptive path=%u R=%u->%u observed_R=%u needed=%u trial_left=%u",
            link->etcp->log_name, link->local_link_id, old, desired, sent_r, needed, a->trial);
        rs->next_choice = 0; etcp_rs_history_changed(link);
    }
}

static void rs_disable_tx(struct ETCP_LINK* link, const char* reason);

// Сравниваем времена отправки, даже если ответы пришли пачкой или в обратном порядке.
// К таблице обращаемся только при одном пропуске. Группу с двумя пропусками проверяем за O(1).
static void rs_failed_group(struct ETCP_LINK* link, struct rs_sent* group, unsigned missing) {
    struct etcp_rs_link* rs = link->rs;
    rs->diag.failed_data += missing;
    if (!link->etcp->rs_stream_limits.max_k || group->base <= rs->policy_after_base || rs->diag.paused_until_us) return;
    group->failed = 1;
    unsigned count = missing;
    for (unsigned i = 0; count == 1 && i < RS_FB_SLOTS; i++) {
        const struct rs_sent* other = &rs->feedback_tx->table[i];
        if (!other->failed || other == group || other->base <= rs->policy_after_base) continue;
        uint64_t a = group->sent_us, b = other->sent_us;
        if ((a > b ? a-b : b-a) < 1000000) count++;
    }
    if (count < 2) return;
    rs->diag.suspensions++;
    rs->history_since_us = rs->diag.paused_until_us = get_time_us() + 5000000;
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[%s] RS pause path=%u failed_DATA=%u within_ms=1000 K=%u R=%u RTT_us=%u retry_ms=5000",
        link->etcp->log_name, link->local_link_id, count, group->k, group->r, rs_profile_rtt_us(link));
    rs_disable_tx(link, "unrecoverable DATA");
    rs->policy_after_base = link->tx_link_serial;
}

static void rs_feedback_record(struct ETCP_LINK* link, const struct rs_report* report) {
    struct etcp_rs_link* rs = link->rs;
    if (!rs || !rs->feedback_tx || report->base >> 32 != link->tx_link_serial >> 32) return;
    struct rs_feedback_tx* fb = rs->feedback_tx;
    struct rs_sent* group = fb->table + rs_feedback_bucket(report->base);
    for (unsigned i = 0; i < RS_FB_WAYS; i++, group++) {
        if (group->base != report->base) continue;
        if (!group->due || !group->tries) return;
        unsigned missing = report->missing;
        int seen = report->state == RS_REPORT_SEEN;
        if ((seen && (group->k != report->k || group->r != report->r || missing > group->k ||
            (missing == group->k && !report->parity[0] && !report->parity[1]) || rs_parity_outside(report->parity, group->r))) ||
            (!seen && (report->state > RS_REPORT_UNKNOWN || report->k || report->r || missing || report->parity[0] || report->parity[1]))) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] invalid RS_REPORT path=%u base=%llu expected=%u/%u report=%u/%u missing=%u state=%u",
                link->etcp->log_name, link->local_link_id, (unsigned long long)report->base, group->k, group->r,
                report->k, report->r, missing, report->state);
            return;
        }
        group->due = 0; fb->pending--;
        if (report->state == RS_REPORT_UNKNOWN) { rs_feedback_unknown(link, group, "RX ledger evicted"); return; }
        if (!seen) missing = group->k;
        unsigned needed = rs_required(missing, report->parity);
        struct etcp_rs_diag* diag = &rs->diag;
        diag->reports++; diag->unrepairable += needed == RS_R_UNKNOWN;
#ifdef ETCP_MULTIPATH_TEST
        if (etcp_rs_test_report) etcp_rs_test_report(link, group->sent_us, group->k, group->r, needed == RS_R_UNKNOWN ? missing : 0);
#endif
        if (group->k == ETCP_RS_ADAPT_K && group->r >= ETCP_RS_ADAPT_MIN_R && group->r <= ETCP_RS_ADAPT_MAX_R) {
            unsigned i = group->r - ETCP_RS_ADAPT_MIN_R;
            diag->profile_reports[i]++; diag->profile_failed[i] += needed == RS_R_UNKNOWN;
            if (group->r == ETCP_RS_ADAPT_MAX_R) {
                if (needed == RS_R_UNKNOWN) diag->above20++;
                else diag->probe_needed[needed > ETCP_RS_ADAPT_MIN_R ? needed - ETCP_RS_ADAPT_MIN_R : 0]++;
            }
        }
        if (needed == RS_R_UNKNOWN) rs_failed_group(link, group, missing);
        if (!diag->paused_until_us && link->etcp->rs_stream_limits.max_k && group->k == ETCP_RS_ADAPT_K && group->r >= ETCP_RS_ADAPT_MIN_R &&
            group->base > rs->policy_after_base)
            rs_reconsider(link, group->r, needed);
        if (needed > ETCP_RS_ADAPT_MIN_R || !seen)
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS_REPORT path=%u base=%llu K=%u R=%u missing=%u parity=%04llx:%016llx needed=%u state=%u",
                link->etcp->log_name, link->local_link_id, (unsigned long long)report->base, group->k, group->r,
                missing, (unsigned long long)report->parity[1], (unsigned long long)report->parity[0], needed, report->state);
        return;
    }
}

unsigned etcp_rs_feedback_recv(struct ETCP_LINK* link, const uint8_t* data, unsigned len, uint64_t now) {
    unsigned size = etcp_rs_feedback_size(data, len);
    if (!size || !etcp_rs_supported(link)) return 0;
    const uint8_t* entry = data + RS_FB_HEADER;
    for (unsigned i = 0; i < data[1]; i++, entry += 8)
        rs_feedback_query(link, rs_read_le(entry, 8), now);
    for (unsigned i = 0; i < data[2]; i++, entry += RS_FB_REPORT) {
        struct rs_report report = {.base = rs_read_le(entry, 8), .k = entry[8], .r = entry[9],
            .missing = entry[10], .state = entry[11], .parity = {rs_read_le(entry + 12, 8), rs_read_le(entry + 20, RS_PARITY_BYTES - 8)}};
        rs_feedback_record(link, &report);
    }
    return size;
}

static void rs_tx_clear(struct ETCP_LINK* link, const char* reason) {
    struct etcp_rs_link* rs = link->rs;
    struct rs_tx_group* tx = &rs->tx;
    if (!tx->base) return;
    if (tx->next && tx->next < tx->k + tx->r) rs->diag.tx_partial++;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS TX path=%u base=%llu sent=%u/%u reason=%s",
        link->etcp->log_name, link->local_link_id, (unsigned long long)tx->base, tx->next, tx->k + tx->r, reason);
    u_free(tx->parity);
    if (tx->codec != rs->codec && tx->codec != rs->probe_codec) rs_free(tx->codec);
    *tx = (struct rs_tx_group){0};
}

static void rs_rx_release_symbols(struct rs_rx_group* rx) {
    for (unsigned i = 0; i < rx->n; i++) { u_free(rx->symbols[i]); rx->symbols[i] = NULL; }
}

static void rs_rx_clear(struct rs_rx_group* rx) {
    rs_rx_release_symbols(rx);
    *rx = (struct rs_rx_group){0};
}

static void rs_expire(struct ETCP_LINK* link, uint64_t now) {
    struct etcp_rs_link* rs = link->rs;
    if (rs->tx.deadline && now >= rs->tx.deadline) rs_tx_clear(link, "deadline");
    for (unsigned i = 0; i < RS_RX_GROUPS; i++) {
        struct rs_rx_group* rx = &rs->rx[i];
        if (!rx->base || now < rx->deadline) continue;
        if (!rx->finished) {
            rs->diag.rx_expired++;
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS RX expired path=%u base=%llu data=%u/%u symbols=%u",
                link->etcp->log_name, link->local_link_id, (unsigned long long)rx->base, rx->data_count, rx->n - rx->r, rx->count);
        }
        if (rx->base > rs->rx_floor) rs->rx_floor = rx->base;
        rs_rx_clear(rx);
    }
}

static void rs_timer(void* arg);

static void rs_rearm(struct ETCP_LINK* link, uint64_t now) {
    struct etcp_rs_link* rs = link->rs;
    uint64_t due = rs->tx.deadline;
    for (unsigned i = 0; i < RS_RX_GROUPS; i++) {
        uint64_t rx = rs->rx[i].deadline;
        if (rx && (!due || rx < due)) due = rx;
    }
    if (rs->timer && due && rs->timer_due <= due) return;
    if (rs->timer) { uasync_cancel_timeout(link->etcp->instance->ua, rs->timer); rs->timer = NULL; }
    rs->timer_due = due;
    if (!due) return;
    rs->timer = uasync_set_timeout(link->etcp->instance->ua, due > now ? (int)((due - now + 99) / 100) : 0, link, rs_timer, "etcp_rs");
    if (!rs->timer) DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] cannot schedule RS expiry path=%u", link->etcp->log_name, link->local_link_id);
}

/* Отбросить незавершённую группу и кодеки отправителя, сохранив декодер и отчёты обоих направлений. */
static void rs_disable_tx(struct ETCP_LINK* link, const char* reason) {
    struct etcp_rs_link* rs = link->rs;
    if (!rs) return;
    rs->next_choice = 0;
    if (rs->choosing) rs->choice_stale = 1;
    if (!rs->profile.k && !rs->tx.base) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS TX disabled path=%u RTT_us=%u old_K=%u old_R=%u reason=%s",
        link->etcp->log_name, link->local_link_id, rs_profile_rtt_us(link), rs->profile.k, rs->profile.r, reason);
    rs_tx_clear(link, reason);
    rs_free(rs->codec); rs->codec = NULL; rs->profile = (struct etcp_rs_profile){0};
    rs_free(rs->probe_codec); rs->probe_codec = NULL; rs->probe_r = rs->adapt_ceiling = 0;
    rs->adapt = (struct rs_adaptation){0}; rs->policy_after_base = link->tx_link_serial;
    rs_rearm(link, get_time_us());
}

static void rs_timer(void* arg) {
    struct ETCP_LINK* link = arg;
    link->rs->timer = NULL;
    uint64_t now = get_time_us();
    rs_expire(link, now); rs_rearm(link, now);
}

static void rs_rx_decoder_reset(struct ETCP_LINK* link, uint32_t stream) {
    struct etcp_rs_link* rs = link->rs;
    for (unsigned i = 0; i < RS_RX_GROUPS; i++) rs_rx_clear(&rs->rx[i]);
    rs->rx_stream = stream; rs->rx_floor = 0; rs->rx_lifetime++;
    rs_rearm(link, get_time_us());
}

void etcp_rs_rx_reset(struct ETCP_LINK* link) {
    struct etcp_rs_link* rs = link->rs;
    link->rs_feedback_rx_incomplete = 0;
    if (!rs) return;
    u_free(rs->feedback_rx); rs->feedback_rx = NULL;
    if (!rs->feedback_tx || !rs->feedback_tx->count) rs->feedback_ready = 0;
    rs_rx_decoder_reset(link, 0);
}

void etcp_rs_rx_generation(struct ETCP_LINK* link, uint32_t stream) {
    if (!link->rs || stream <= link->rs->rx_stream) return;
    rs_rx_decoder_reset(link, stream);
}

void etcp_rs_tx_generation(struct ETCP_LINK* link) {
    struct etcp_rs_link* rs = link->rs;
    if (!rs) return;
    rs_tx_clear(link, "generation");
    rs->policy_after_base = rs->history_since_us = rs->diag.paused_until_us = 0;
    rs_free(rs->codec); rs->codec = NULL; rs->profile = (struct etcp_rs_profile){0}; rs->next_choice = 0;
    rs_free(rs->probe_codec); rs->probe_codec = NULL; rs->probe_r = rs->adapt_ceiling = 0;
    if (rs->feedback_tx) rs->diag.unknown += rs->feedback_tx->pending;
    u_free(rs->feedback_tx); rs->feedback_tx = NULL;
    if (!rs->feedback_rx || !rs->feedback_rx->count) rs->feedback_ready = 0;
    rs->adapt = (struct rs_adaptation){0};
}

void etcp_rs_reset(struct ETCP_LINK* link) {
    struct etcp_rs_link* rs = link->rs;
    link->rs_lifetime++; link->rs_last_symbol_us = 0; link->rs_slot_us = 0; link->rs_feedback_rx_incomplete = 0;
    if (!rs) return;
    if (rs->timer) uasync_cancel_timeout(link->etcp->instance->ua, rs->timer);
    if (rs->feedback_timer) uasync_cancel_timeout(link->etcp->instance->ua, rs->feedback_timer);
    rs_tx_clear(link, "reset");
    for (unsigned i = 0; i < RS_RX_GROUPS; i++) rs_rx_clear(&rs->rx[i]);
    rs_free(rs->codec); rs_free(rs->probe_codec);
    u_free(rs->feedback_tx); u_free(rs->feedback_rx); u_free(rs); link->rs = NULL;
}

static struct crypto_pool* rs_pool(struct UTUN_INSTANCE* inst) {
    if (inst->destroying || inst->rs_stopping) return NULL;
    if (!inst->rs_pool) inst->rs_pool = crypto_pool_create(inst->ua, 1, 32, 4 * 1024 * 1024, "etcp-rs");
    return inst->rs_pool;
}

void etcp_rs_instance_stop(struct UTUN_INSTANCE* inst) {
    inst->rs_stopping = 1;
    crypto_pool_destroy(inst->rs_pool); inst->rs_pool = NULL;
}

static int rs_job_live(const struct ETCP_LINK* link, uint32_t lifetime) {
    const struct ETCP_CONN* conn = link->etcp;
    return !conn->instance->destroying && !conn->instance->rs_stopping && !conn->close_requested &&
        !conn->reinit_pending && !link->closing && link->initialized && link->rs && link->rs_lifetime == lifetime;
}

static int rs_submit(struct ETCP_LINK* link, const struct crypto_task* task) {
    struct crypto_pool* pool = rs_pool(link->etcp->instance);
    if (!pool || etcp_conn_ref_take(link->etcp)) return -1;
    link->active_users++;
    int rc = crypto_pool_submit(pool, task);
    if (rc) {
        struct ETCP_CONN* conn = link->etcp;
        etcp_link_release(link); etcp_conn_ref_free(conn);
    }
    return rc;
}

struct rs_choice_job {
    struct ETCP_LINK* link; // Используется только завершением в uasync.
    struct rs_codec *codec, *probe_codec;
    struct etcp_rs_profile profile;
    uint32_t lifetime, stream, rtt, slot, budget, revision, cap;
    struct etcp_rs_limits limits;
    unsigned count;
    uint8_t old_k, old_r, unchanged, target_r, old_probe_r, probe_r, ceiling;
    uint8_t recent, provisional; // Окна с подтверждённым ухудшением и факт выбора по короткой истории.
    int result;
    struct ETCP_LOSS_SAMPLE samples[];
};

static unsigned rs_adaptive_target(const struct etcp_rs_link* rs) {
    if (rs->adapt.trial) return ETCP_RS_MAX_R;
    return rs->adapt.target ? rs->adapt.target : ETCP_RS_ADAPT_MIN_R;
}

static int rs_profile_fits(uint32_t rtt, uint32_t slot, uint32_t budget, unsigned k, unsigned r, struct etcp_rs_limits limits) {
    return slot && (uint64_t)(k + r - 1) * slot <= budget &&
        rs_profile_allowed((struct etcp_rs_profile){.k = k, .r = r}, rtt, limits);
}

static void rs_choose_work(void* arg) {
    struct rs_choice_job* job = arg;
    const unsigned cap = job->cap;
    unsigned max_k = rs_policy_k(job->rtt, job->limits);
    // Учитываем время всех символов при выборе. Срок уже начатой пачки отдельный.
    if (job->budget > job->rtt) job->budget = job->rtt;
    const unsigned slots = job->slot ? job->budget / job->slot : 0;
    unsigned top = ETCP_RS_ADAPT_K * cap / 1000;
    if (slots < ETCP_RS_ADAPT_K || max_k < ETCP_RS_ADAPT_K) top = 0;
    else if (top > slots - (ETCP_RS_ADAPT_K - 1)) top = slots - (ETCP_RS_ADAPT_K - 1);
    while (top >= ETCP_RS_ADAPT_MIN_R && !rs_profile_fits(job->rtt, job->slot, job->budget, ETCP_RS_ADAPT_K, top, job->limits)) top--;
    if (top < ETCP_RS_ADAPT_MIN_R && max_k == ETCP_RS_ADAPT_K) max_k /= 2;
    job->result = rs_choose_for_k(job->samples, job->count, job->slot, job->budget, max_k, cap, 16, job->target_r, &job->profile);
    // У первых потерь мало веса в большой чистой истории. Короткий профиль проверяем тем же
    // проигрыванием. Внутри интервала после отсечения краёв нужна хотя бы одна потеря.
    if (!job->result && !job->profile.k && job->recent) {
        if (max_k > 32) max_k = 32;
        job->result = rs_choose_for_k(job->samples + job->count - job->recent, job->recent,
            job->slot, job->budget, max_k, cap, 1, 0, &job->profile);
        job->provisional = !!job->profile.k;
    }
    if (!job->result && job->profile.k == ETCP_RS_ADAPT_K) {
        job->ceiling = top;
        if (job->profile.r < top) job->probe_r = top;
    }
    job->unchanged = job->old_k == job->profile.k && job->old_r == job->profile.r;
    if (!job->result && !job->unchanged && job->profile.k)
        job->result = rs_init(&job->codec, job->profile.k + job->profile.r, job->profile.r, PACKET_DATA_SIZE + RS_HEADER_SIZE);
    if (!job->result && job->probe_r && job->probe_r != job->old_probe_r)
        job->result = rs_init(&job->probe_codec, ETCP_RS_ADAPT_K + job->probe_r, job->probe_r, PACKET_DATA_SIZE + RS_HEADER_SIZE);
}

/* Сколько последних окон отдать подбору. Непрерывная чистая серия отделяет старые потери от новых.
 * Сохраняем саму серию как контекст для первых новых потерь. Ноль — канал пока остаётся чистым. */
static unsigned rs_history_span(const struct ETCP_LINK* link) {
    uint64_t newer = 0;
    unsigned clean = 0, losses = 0, count = 0;
    for (unsigned n = 1; n <= link->loss_history_count; n++) {
        unsigned pos = (link->loss_history_next + ETCP_LOSS_HISTORY_SIZE - n) % ETCP_LOSS_HISTORY_SIZE;
        const struct ETCP_LOSS_SAMPLE* sample = &link->loss_history[pos];
        if (link->rs && sample->reported_us < link->rs->history_since_us) break;
        count++;
        if (sample->end_serial + ETCP_LOSS_WINDOW_PACKETS != newer) clean = 0;
        newer = sample->end_serial;
        losses += sample->lost;
        clean = sample->lost ? 0 : clean + 1;
        if (clean == RS_CLEAN_WINDOWS) return losses ? n : 0;
    }
    return losses || (link->rs && link->rs->profile.k) ? count : 0;
}

/* Между запуском worker и применением профиля путь мог уже восстановиться. */
static void rs_choose_done(void* arg) {
    struct rs_choice_job* job = arg;
    struct ETCP_LINK* link = job->link;
    struct ETCP_CONN* conn = link->etcp;
    if (rs_job_live(link, job->lifetime)) {
        struct etcp_rs_link* rs = link->rs;
        rs->choosing = 0;
        uint32_t rtt = rs_profile_rtt_us(link);
        if (rs->choice_stale || job->revision != conn->rs_policy_revision) {
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS stale profile discarded path=%u revision=%u current=%u tx_disabled_during_job=%u",
                conn->log_name, link->local_link_id, job->revision, conn->rs_policy_revision, rs->choice_stale);
            rs->next_choice = 0; etcp_rs_history_changed(link);
        } else if (rtt < ETCP_RS_MIN_RTT_US) rs_disable_tx(link, "short RTT");
        else if (job->result) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] RS profile job failed path=%u rc=%d", conn->log_name, link->local_link_id, job->result);
        } else if (job->stream == link->tx_link_serial >> 32 && rs_profile_allowed(job->profile, rtt, job->limits)) {
            if (!job->unchanged) {
                if (rs->codec != rs->tx.codec) rs_free(rs->codec);
                rs->codec = job->codec; job->codec = NULL;
            }
            if (job->probe_r != rs->probe_r) {
                if (rs->probe_codec != rs->tx.codec) rs_free(rs->probe_codec);
                rs->probe_codec = job->probe_codec; job->probe_codec = NULL; rs->probe_r = job->probe_r;
            }
            rs->adapt_ceiling = job->ceiling;
            rs->profile = job->profile;
            if (rs->profile.k && rs->diag.paused_until_us) {
                rs->diag.paused_until_us = 0;
                rs->diag.resumed++;
                rs->policy_after_base = link->tx_link_serial;
                DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[%s] RS resumed path=%u K=%u R=%u fresh_windows=%u",
                    conn->log_name, link->local_link_id, rs->profile.k, rs->profile.r, job->count);
            }
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS profile path=%u K=%u R=%u R95=%u RTT_us=%u parity_cap_pm=%u "
                "covered=%u/%u timely=%u wait_us=%u target_us=%u above_limit=%u uncovered=%u slot_us=%u budget_us=%u "
                "reports=%u recent=%u provisional=%u observed=%llu failed=%llu",
                conn->log_name,
                link->local_link_id, rs->profile.k, rs->profile.r, rs->profile.base_r, job->rtt, job->cap,
                rs->profile.covered, rs->profile.eligible, rs->profile.timely, rs->profile.wait_us, RS_TARGET_US, rs->profile.impossible,
                rs->profile.eligible - rs->profile.covered - rs->profile.impossible, job->slot, job->budget, job->count, job->recent, job->provisional,
                (unsigned long long)rs->diag.reports, (unsigned long long)rs->diag.unrepairable);
            if (job->target_r != rs_adaptive_target(rs)) {
                rs->next_choice = 0; etcp_rs_history_changed(link);
            }
        } else if (job->stream == link->tx_link_serial >> 32) {
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS profile superseded by RTT path=%u measured_us=%u current_us=%u K=%u R=%u",
                conn->log_name, link->local_link_id, job->rtt, rtt, job->profile.k, job->profile.r);
        }
    }
    rs_free(job->codec); rs_free(job->probe_codec); u_free(job);
    etcp_link_release(link); etcp_conn_ref_free(conn);
}

void etcp_rs_history_changed(struct ETCP_LINK* link) {
    if (!etcp_rs_supported(link) || !link->etcp->rs_stream_limits.max_k || !link->loss_history_count) return;
    uint32_t rtt = rs_profile_rtt_us(link);
    if (rtt < ETCP_RS_MIN_RTT_US) { rs_disable_tx(link, "short RTT"); return; }
    struct etcp_rs_link* state = link->rs;
    if (state && state->diag.paused_until_us) {
        if (get_time_us() < state->diag.paused_until_us) return;
        const struct ETCP_LOSS_SAMPLE* last = &link->loss_history[(link->loss_history_next + ETCP_LOSS_HISTORY_SIZE - 1) % ETCP_LOSS_HISTORY_SIZE];
        if (last->end_serial <= state->policy_after_base) return;
    }
    unsigned count = rs_history_span(link);
    if (!count) { rs_disable_tx(link, "consecutive clean LOSS_REPORT windows"); return; }
    if (link->etcp->rs_budget.limited && !link->etcp->rs_budget.parity_Bps) return;
    unsigned last = (link->loss_history_next + ETCP_LOSS_HISTORY_SIZE - 1) % ETCP_LOSS_HISTORY_SIZE;
    const struct ETCP_LOSS_SAMPLE* fresh = &link->loss_history[last];
    const struct ETCP_LOSS_SAMPLE* prior = &link->loss_history[(last + ETCP_LOSS_HISTORY_SIZE - 1) % ETCP_LOSS_HISTORY_SIZE];
    unsigned recent = fresh->lost >= 2;
    // В одном ACK может прийти несколько окон. Чистое последнее окно не отменяет потери в предыдущих.
    if (count > 1 && prior->lost && prior->lost + fresh->lost >= 2 &&
        prior->end_serial + ETCP_LOSS_WINDOW_PACKETS == fresh->end_serial) recent = 2;
    if (!recent && count < 4) return;
    struct etcp_rs_link* rs = rs_link(link);
    if (!rs) return;
    uint64_t now = get_time_us();
    if (rs->choosing || now < rs->next_choice) return;
    rs->next_choice = now + (rs->profile.k ? RS_RESELECT_US : RS_START_RETRY_US);
    size_t bytes = sizeof(struct rs_choice_job) + count * sizeof(struct ETCP_LOSS_SAMPLE);
    struct rs_choice_job* job = u_calloc(1, bytes);
    if (!job) { DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate RS profile job path=%u", link->etcp->log_name, link->local_link_id); return; }
    job->link = link; job->lifetime = link->rs_lifetime; job->stream = link->tx_link_serial >> 32;
    job->rtt = rtt; job->slot = rs_slot_us(link); job->budget = etcp_rs_budget_us(link); job->count = count;
    job->recent = recent;
    job->old_k = rs->profile.k; job->old_r = rs->profile.r;
    job->limits = link->etcp->rs_stream_limits; job->revision = link->etcp->rs_policy_revision;
    job->cap = rs_budget_cap(link, now);
    unsigned policy = rs_policy_cap(rtt, job->limits);
    if (job->cap > policy) job->cap = policy;
    job->target_r = rs_adaptive_target(rs); job->old_probe_r = rs->probe_r;
    unsigned oldest = (link->loss_history_next + ETCP_LOSS_HISTORY_SIZE - count) % ETCP_LOSS_HISTORY_SIZE;
    for (unsigned i = 0; i < count; i++) job->samples[i] = link->loss_history[(oldest + i) % ETCP_LOSS_HISTORY_SIZE];
    if (rs_submit(link, &(struct crypto_task){rs_choose_work, rs_choose_done, job, bytes})) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] RS profile job rejected path=%u", link->etcp->log_name, link->local_link_id);
        u_free(job); return;
    }
    rs->choosing = 1; rs->choice_stale = 0;
}

void etcp_rs_set_budget(struct ETCP_CONN* conn, struct etcp_rs_budget budget) {
    if (!conn || (budget.limited && !conn->rs_stream_limits.max_k)) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "RS budget requires an active Low Latency connection"); return;
    }
    if (!budget.limited) budget.parity_Bps = 0;
    if (budget.limited == conn->rs_budget.limited && budget.parity_Bps == conn->rs_budget.parity_Bps) return;
    conn->rs_budget = budget; conn->rs_policy_revision++;
    if (!budget.limited || !budget.parity_Bps) conn->rs_next_block_us = 0;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS local budget limited=%d parity_Bps=%u revision=%u",
        conn->log_name, budget.limited, budget.parity_Bps, conn->rs_policy_revision);
    for (struct ETCP_LINK* l = conn->links; l; l = l->next) {
        if (l->rs) l->rs->next_choice = 0;
        if (!l->closing && !conn->close_requested) etcp_rs_history_changed(l);
    }
}

void etcp_rs_set_stream_limits(struct ETCP_CONN* conn, struct etcp_rs_limits limits) {
    if (!conn || ((limits.max_k || limits.parity8) && !etcp_rs_limits_valid(limits))) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "RS stream limits invalid K=%u R8=%u", limits.max_k, limits.parity8); return;
    }
    if (conn->rs_stream_limits.max_k == limits.max_k && conn->rs_stream_limits.parity8 == limits.parity8) return;
    conn->rs_stream_limits = limits; conn->rs_policy_revision++;
    if (!limits.max_k) etcp_tx_set_stream_queue(conn, 0);
    if (!limits.max_k) { conn->rs_budget = (struct etcp_rs_budget){0}; conn->rs_next_block_us = 0; }
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[%s] ETCP TX mode=%s RS Kmax=%u R8max=%u revision=%u",
        conn->log_name, limits.max_k ? "Low Latency" : "High Speed", limits.max_k, limits.parity8, conn->rs_policy_revision);
    for (struct ETCP_LINK* link = conn->links; link; link = link->next) {
        if (!link->closing && !conn->close_requested) adaptive_update_policy(link);
        struct etcp_rs_link* rs = link->rs;
        if (rs) {
            rs->adapt = (struct rs_adaptation){0}; rs->next_choice = 0;
            rs->history_since_us = rs->diag.paused_until_us = 0;
            rs->policy_after_base = link->tx_link_serial;
        }
        if (!limits.max_k) rs_disable_tx(link, "High Speed");
        else if (!link->closing && !conn->close_requested) etcp_rs_history_changed(link);
    }
}

int etcp_rs_data_block(struct ETCP_LINK* link, const struct ETCP_TX_ATTEMPT* attempt, unsigned payload_len,
                      unsigned max_symbol, struct etcp_rs_block* block) {
    struct etcp_rs_link* rs = link->rs;
    if (!rs || !link->etcp->rs_stream_limits.max_k) return 0;
    uint32_t rtt = rs_profile_rtt_us(link);
    if (rtt < ETCP_RS_MIN_RTT_US) { rs_disable_tx(link, "short RTT"); return 0; }
    uint64_t now = get_time_us();
    struct rs_tx_group* tx = &rs->tx;
    if (tx->base && (tx->base >> 32 != attempt->link_serial >> 32 || (tx->deadline && now >= tx->deadline) ||
        max_symbol < tx->size)) rs_tx_clear(link, "generation, deadline or MTU");
    unsigned size = payload_len + ETCP_RS_SYMBOL_HEADER_SIZE;
    if (!tx->base) {
        const struct ETCP_CONN* conn = link->etcp;
        if (conn->rs_budget.limited && (!conn->rs_budget.parity_Bps || now < conn->rs_next_block_us)) return 0;
        unsigned k = rs->profile.k, r = rs->profile.r;
        uint32_t slot = rs_slot_us(link), budget = etcp_rs_budget_us(link);
        if (!rs->codec || !k || !rs_profile_fits(rtt, slot, budget, k, r, link->etcp->rs_stream_limits) || size > max_symbol ||
            (uint64_t)(uint32_t)attempt->link_serial + k - 1 > UINT32_MAX) return 0;
        struct rs_codec* codec = rs->codec;
        if (k == ETCP_RS_ADAPT_K && r < rs->probe_r && rs->probe_codec &&
            rs_profile_fits(rtt, slot, budget, k, rs->probe_r, link->etcp->rs_stream_limits)) {
            uint32_t rng = rs->adapt.rng;
            if (!rng) rng = (uint32_t)link->etcp->reset_id ^ (uint32_t)attempt->link_serial ^ UINT32_C(0xe63ef2ab);
            if (!rng) rng = 1;
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; rs->adapt.rng = rng;
            if (!(rng & 15)) { r = rs->probe_r; codec = rs->probe_codec; }
        }
        tx->parity = u_calloc(r, max_symbol);
        if (!tx->parity) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate RS parity path=%u", link->etcp->log_name, link->local_link_id);
            return 0;
        }
        tx->base = attempt->link_serial; tx->k = k; tx->r = r; tx->size = max_symbol; tx->codec = codec;
    }
    if (tx->next >= tx->k || size > tx->size || attempt->link_serial != tx->base + tx->next) return 0;
    *block = (struct etcp_rs_block){tx->base, tx->size, tx->next, tx->k + tx->r, tx->r};
    return 1;
}

unsigned etcp_rs_parity_size(struct ETCP_LINK* link) {
    if (!link->rs || !link->rs->tx.base) return 0;
    uint32_t rtt = rs_profile_rtt_us(link);
    if (rtt < ETCP_RS_MIN_RTT_US) { rs_disable_tx(link, "short RTT"); return 0; }
    const struct rs_tx_group* tx = &link->rs->tx;
    unsigned size = ETCP_RS_HEADER_SIZE + tx->size;
    if ((tx->deadline && get_time_us() >= tx->deadline) || tx->base >> 32 != link->tx_link_serial >> 32 ||
        (int)(ETCP_ACK_BASE_SIZE + size + 1) > link->mtu - etcp_link_network_overhead(link) - SC_ENCRYPT_OVERHEAD) {
        rs_tx_clear(link, "deadline, generation or MTU"); return 0;
    }
    return tx->next >= tx->k && tx->next < tx->k + tx->r ? size : 0;
}

static void rs_write_header(const struct etcp_rs_block* block, uint8_t* data) {
    data[0] = ETCP_SECTION_RS_BLOCK; data[1] = block->index; data[2] = block->n; data[3] = block->r;
    rs_write_le(data + 4, block->symbol_size, 2); rs_write_le(data + 6, block->base, 8);
}

void etcp_rs_write_data(const struct etcp_rs_block* block, uint8_t* data, uint32_t seq, uint16_t attempt,
                        const uint8_t* payload, uint16_t size) {
    rs_write_header(block, data); data += ETCP_RS_HEADER_SIZE;
    rs_write_le(data, seq, 4); rs_write_le(data + 4, attempt, 2); rs_write_le(data + 6, size, 2);
    memcpy(data + ETCP_RS_SYMBOL_HEADER_SIZE, payload, size);
}

void etcp_rs_write_parity(const struct ETCP_LINK* link, uint8_t* data) {
    const struct rs_tx_group* tx = &link->rs->tx;
    struct etcp_rs_block block = {tx->base, tx->size, tx->next, tx->k + tx->r, tx->r};
    rs_write_header(&block, data);
    memcpy(data + ETCP_RS_HEADER_SIZE, tx->parity + (tx->next - tx->k) * tx->size, tx->size);
}

void etcp_rs_tx_reject(struct ETCP_LINK* link) {
    if (link->rs && !link->rs->tx.deadline) rs_tx_clear(link, "send rejected");
}

void etcp_rs_tx_complete(const struct ETCP_DGRAM* dgram, const struct ETCP_TX_ATTEMPT* attempt, uint64_t now) {
    struct ETCP_LINK* link = dgram->link;
    // Иначе пауза между DATA по обе стороны пачки parity учитывается второй раз при прогнозе.
    if (attempt || dgram->rs_parity_bytes) {
        uint64_t last = link->rs_last_symbol_us;
        link->rs_last_symbol_us = now;
        if (last && now > last && now - last <= 300000) {
            uint32_t slot = (uint32_t)(now - last);
            link->rs_slot_us = link->rs_slot_us ? (7 * link->rs_slot_us + slot + 4) / 8 : slot;
        }
    }
    if (!link->rs || !link->rs->tx.base) return;
    struct rs_tx_group* tx = &link->rs->tx;
    if (!dgram->rs_offset) {
        if (attempt && tx->next < tx->k) rs_tx_clear(link, "plain DATA");
        return;
    }
    if (!attempt) {
        link->rs->diag.tx_parity++;
        if (++tx->next >= tx->k + tx->r) rs_tx_clear(link, "parity sent");
        return;
    }
    link->rs->diag.tx_data++;
    if (!tx->next) {
        // Резервируем сразу все R после первой успешной DATA. Пропущенная группа не задерживает обычные DATA.
        struct ETCP_CONN* conn = link->etcp;
        uint32_t rate = conn->rs_budget.parity_Bps;
        if (conn->rs_budget.limited && rate) {
            uint64_t cost = (uint64_t)tx->r * rs_line_cost(link, tx->size);
            conn->rs_next_block_us = now + (cost * 1000000 + rate - 1) / rate;
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] RS reserve path=%u bytes=%llu next_us=%llu", conn->log_name,
                link->local_link_id, (unsigned long long)cost, (unsigned long long)conn->rs_next_block_us);
        }
        tx->deadline = now + etcp_rs_budget_us(link); rs_rearm(link, now);
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS TX start path=%u base=%llu K=%u R=%u size=%u budget_us=%u",
            link->etcp->log_name, link->local_link_id, (unsigned long long)tx->base, tx->k, tx->r, tx->size,
            (unsigned)(tx->deadline - now));
    }
    uint8_t* parity[ETCP_RS_MAX_R];
    for (unsigned i = 0; i < tx->r; i++) parity[i] = tx->parity + i * tx->size;
    unsigned offset = dgram->rs_offset + ETCP_RS_HEADER_SIZE;
    if (rs_accumulate_symbol(tx->codec, tx->next, dgram->data + offset, dgram->data_len - offset, parity, tx->size) != RS_OK) {
        rs_tx_clear(link, "encoder error"); return;
    }
    if (++tx->next == tx->k) etcp_conn_wake_sender(link->etcp);
}

int etcp_rs_parse(const uint8_t* data, unsigned size, struct etcp_rs_block* block) {
    if (size < ETCP_RS_HEADER_SIZE || !data[3] || data[3] >= data[2] || data[2] > RS_MAX_N || data[1] >= data[2]) return 0;
    unsigned k = data[2] - data[3], symbol_size = rs_read16(data + 4);
    if (k < ETCP_RS_MIN_K || k > ETCP_RS_MAX_K || (k & (k - 1)) || data[3] * 1000 > k * ETCP_RS_WIRE_CAP_PER_MILLE ||
        symbol_size < ETCP_RS_SYMBOL_HEADER_SIZE ||
        symbol_size > PACKET_DATA_SIZE - ETCP_RS_HEADER_SIZE - ETCP_ACK_BASE_SIZE) return 0;
    uint64_t base = 0;
    for (unsigned i = 0; i < 8; i++) base |= (uint64_t)data[6 + i] << (8 * i);
    if (!(base >> 40) || !(uint8_t)(base >> 32) || !(uint32_t)base || (uint64_t)(uint32_t)base + k - 1 > UINT32_MAX) return 0;
    unsigned len = size - ETCP_RS_HEADER_SIZE;
    if (data[1] < k) {
        if (len < ETCP_RS_SYMBOL_HEADER_SIZE || len > symbol_size || rs_read16(data + ETCP_RS_HEADER_SIZE + 6) !=
            len - ETCP_RS_SYMBOL_HEADER_SIZE) return 0;
    } else if (len != symbol_size) return 0;
    *block = (struct etcp_rs_block){base, symbol_size, data[1], data[2], data[3]};
    return 1;
}

struct rs_decode_job {
    struct ETCP_LINK* link; // Только для done.
    uint8_t* symbols[RS_MAX_N];
    uint8_t* output;
    uint64_t base, deadline;
    uint32_t lifetime, rx_lifetime;
    uint16_t size;
    uint8_t n, r;
    int result;
};

static void rs_decode_work(void* arg) {
    struct rs_decode_job* job = arg;
    struct rs_codec* codec = NULL;
    job->result = rs_init(&codec, job->n, job->r, job->size + RS_HEADER_SIZE);
    if (!job->result) {
        const uint8_t* input[RS_MAX_N];
        uint8_t* output[ETCP_RS_MAX_K] = {0};
        for (unsigned i = 0; i < job->n; i++) input[i] = job->symbols[i];
        for (unsigned i = 0, missing = 0; i < (unsigned)job->n - job->r; i++)
            if (!job->symbols[i]) output[i] = job->output + missing++ * job->size;
        job->result = rs_recover_symbols(codec, input, output, job->size);
    }
    rs_free(codec);
}

static struct rs_rx_group* rs_find_rx(struct etcp_rs_link* rs, uint64_t base) {
    for (unsigned i = 0; i < RS_RX_GROUPS; i++) if (rs->rx[i].base == base) return &rs->rx[i];
    return NULL;
}

static int rs_test_bit(const uint64_t* bits, unsigned index) {
    return !!(bits[index / 64] & (UINT64_C(1) << (index % 64)));
}

static void rs_set_bit(uint64_t* bits, unsigned index) {
    bits[index / 64] |= UINT64_C(1) << (index % 64);
}

int etcp_rs_recovered(const struct ETCP_LINK* link, uint64_t serial) {
    if (!link->rs) return 0;
    for (unsigned i = 0; i < RS_RX_GROUPS; i++) {
        const struct rs_rx_group* rx = &link->rs->rx[i];
        if (rx->base && serial >= rx->base && serial - rx->base < (unsigned)(rx->n - rx->r) &&
            rs_test_bit(rx->recovered, (unsigned)(serial - rx->base))) return 1;
    }
    return 0;
}

static void rs_decode_done(void* arg) {
    struct rs_decode_job* job = arg;
    struct ETCP_LINK* link = job->link;
    struct ETCP_CONN* conn = link->etcp;
    if (rs_job_live(link, job->lifetime) && link->rs->rx_lifetime == job->rx_lifetime && get_time_us() < job->deadline) {
        struct rs_rx_group* rx = rs_find_rx(link->rs, job->base);
        if (rx && rx->decoding && rx->deadline == job->deadline) {
            rx->finished = 1; rx->decoding = 0;
            if (job->result) {
                link->rs->diag.rx_decode_failed++;
                DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] RS decode failed path=%u base=%llu rc=%d",
                    conn->log_name, link->local_link_id, (unsigned long long)job->base, job->result);
            } else {
                unsigned restored = 0;
                conn->callbacks_running++;
                for (unsigned i = 0, missing = 0; i < (unsigned)job->n - job->r; i++) {
                    if (job->symbols[i]) continue;
                    const uint8_t* symbol = job->output + missing++ * job->size;
                    if (rs_test_bit(rx->data_seen, i)) continue;
                    int delivered = etcp_rs_deliver(link, job->base + i, symbol, job->size);
                    if (!rs_job_live(link, job->lifetime) || link->rs->rx_lifetime != job->rx_lifetime ||
                        rx->base != job->base || rx->deadline != job->deadline) break;
                    if (delivered) {
                        rs_set_bit(rx->recovered, i); link->rs->diag.rx_restored++; restored++;
                        etcp_rx_note_rs_repair(link, job->base + i, get_time_us());
                    }
                }
                conn->callbacks_running--;
                DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] RS RX recovered path=%u base=%llu DATA=%u",
                    conn->log_name, link->local_link_id, (unsigned long long)job->base, restored);
            }
        }
    }
    for (unsigned i = 0; i < job->n; i++) u_free(job->symbols[i]);
    u_free(job->output); u_free(job);
    etcp_link_release(link); etcp_conn_ref_free(conn);
}

static void rs_decode_submit(struct ETCP_LINK* link, struct rs_rx_group* rx) {
    unsigned missing = rx->n - rx->r - rx->data_count;
    struct rs_decode_job* job = u_calloc(1, sizeof(*job));
    if (!job || !(job->output = u_malloc(missing * rx->size))) {
        link->rs->diag.rx_decode_failed++;
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate RS decode path=%u", link->etcp->log_name, link->local_link_id);
        u_free(job); rs_rx_release_symbols(rx); rx->finished = 1; return;
    }
    job->link = link; job->base = rx->base; job->deadline = rx->deadline; job->lifetime = link->rs_lifetime;
    job->rx_lifetime = link->rs->rx_lifetime; job->size = rx->size; job->n = rx->n; job->r = rx->r;
    memcpy(job->symbols, rx->symbols, sizeof(job->symbols));
    size_t bytes = sizeof(*job) + (rx->count + missing) * rx->size;
    if (rs_submit(link, &(struct crypto_task){rs_decode_work, rs_decode_done, job, bytes})) {
        link->rs->diag.rx_decode_failed++;
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] RS decode job rejected path=%u base=%llu", link->etcp->log_name,
            link->local_link_id, (unsigned long long)rx->base);
        u_free(job->output); u_free(job); rs_rx_release_symbols(rx); rx->finished = 1; return;
    }
    memset(rx->symbols, 0, sizeof(rx->symbols)); rx->decoding = 1;
}

void etcp_rs_rx_block(struct ETCP_LINK* link, const struct etcp_rs_block* block, const uint8_t* symbol, unsigned length, uint64_t now) {
    uint32_t stream = block->base >> 32;
    if (stream < link->rx_order.stream || (uint8_t)stream != link->remote_link_id) return;
    struct etcp_rs_link* rs = rs_link(link);
    if (!rs || stream < rs->rx_stream) return;
    etcp_rs_rx_generation(link, stream); rs_expire(link, now);
    struct rs_rx_group* rx = rs_find_rx(rs, block->base);
    if (!rx) {
        if (block->base <= rs->rx_floor) return;
        for (unsigned i = 0; i < RS_RX_GROUPS; i++) {
            struct rs_rx_group* candidate = &rs->rx[i];
            if (!candidate->base) { rx = candidate; break; }
            if (!rx || candidate->base < rx->base) rx = candidate;
        }
        if (rx->base && block->base <= rx->base) return;
        if (rx->base && !rx->finished) {
            rs->diag.rx_evicted++;
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] RS RX evicted path=%u base=%llu",
                link->etcp->log_name, link->local_link_id, (unsigned long long)rx->base);
        }
        if (rx->base > rs->rx_floor) rs->rx_floor = rx->base;
        rs_rx_clear(rx);
        rx->base = block->base; rx->deadline = now + ETCP_RS_RX_TTL_US; rx->size = block->symbol_size; rx->n = block->n; rx->r = block->r;
        rs_rearm(link, now);
    }
    if (rx->size != block->symbol_size || rx->n != block->n || rx->r != block->r) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] inconsistent RS block path=%u base=%llu", link->etcp->log_name,
            link->local_link_id, (unsigned long long)block->base); return;
    }
    unsigned k = rx->n - rx->r;
    int data = block->index < k;
    uint64_t* seen = data ? rx->data_seen : rx->parity_seen;
    unsigned index = data ? block->index : block->index - k;
    if (rx->finished || rs_test_bit(seen, index)) return;
    if (!rx->decoding) {
        uint8_t* saved = u_calloc(1, rx->size);
        if (!saved) {
            DEBUG_WARN(DEBUG_CATEGORY_ETCP, "[%s] cannot save RS block path=%u", link->etcp->log_name, link->local_link_id);
            return;
        }
        memcpy(saved, symbol, length); rx->symbols[block->index] = saved;
    }
    rs_set_bit(seen, index);
    if (rx->decoding) return;
    rx->count++;
    if (data) rx->data_count++;
    if (rx->data_count == k) {
        rs_rx_release_symbols(rx);
        rx->finished = 1;
    } else if (rx->count >= k) rs_decode_submit(link, rx);
}
