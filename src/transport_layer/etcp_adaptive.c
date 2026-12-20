#include "etcp_adaptive.h"
#include "etcp_tx_stats.h"
#include "pkt_normalizer.h"
#include "../lib/debug_config.h"
#include "../lib/mem.h"
#include <string.h>

static uint32_t clamp(uint64_t x, uint32_t low, uint32_t high) {
    return x > high ? high : x < low ? low : (uint32_t)x;
}

static uint32_t maximum(uint32_t a, uint32_t b) {
    return a > b ? a : b;
}

int adaptive_init(struct ETCP_LINK* link) {
    link->adaptive = u_calloc(1, sizeof(*link->adaptive));
    if (link->adaptive) return 0;
    DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot allocate adaptive UDP controller", link->etcp->log_name);
    return -1;
}

static enum adaptive_policy path_policy(const struct ETCP_LINK* link) {
    return link->etcp->rs_stream_limits.max_k ? ADAPTIVE_LATENCY : ADAPTIVE_SPEED;
}

void adaptive_start(struct ETCP_LINK* link, uint32_t mss, uint32_t* cwnd, uint32_t* pace) {
    struct bbr* b = link->bbr;
    struct adaptive_path* u = link->adaptive;
    enum adaptive_model model = u->model;
    if (link->timeline.epoch) memset(u, 0, sizeof(*u));
    u->policy = path_policy(link);
    u->model = model;
    b->mode = BBR_PROBE_BW;
    b->cycle_idx = BBR_BW_PROBE_CRUISE;
    b->bootstrap_active = 0;
    *pace = 125000;
    *cwnd = 4*mss;
    b->udp = (struct bbr_udp_probe){.safe_rate=*pace, .safe_cwnd=*cwnd, .started_tb=get_time_tb()};
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[%s] adaptive BBR UDP path=%u mode=%s pace_Bps=%u window=%u",
        link->etcp->log_name, b->link_id, u->policy == ADAPTIVE_SPEED ? "high-speed" : "low-latency", *pace, *cwnd);
}

static void record(struct bbr* b, unsigned from, unsigned reason, uint32_t before, uint32_t after, uint32_t rx) {
    struct bbr_diag_event* e = &b->diag_history[b->diag_seq++ % BBR_DIAG_HISTORY];
    *e = (struct bbr_diag_event){.at_tb=get_time_tb(), .from=from, .to=bbr_diagnostic_phase(b), .reason=reason,
        .cwnd_before=before, .cwnd_after=after, .delivery_Bps=rx, .rtt_us=b->min_rtt_us};
    b->diag_reason = reason;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive %s->%s reason=%s base_Bps=%u RX_Bps=%u cwnd=%u",
        b->link_id, bbr_diag_phase_name(from), bbr_diag_phase_name(e->to), bbr_diag_reason_name(reason), b->udp.safe_rate, rx, after);
}

static void steady(struct bbr* b) {
    struct bbr_udp_probe* p = &b->udp;
    b->mode = BBR_PROBE_BW;
    p->started_tb = get_time_tb();
    p->deadline_tb = 0;
    p->draining = 0;
    p->step_rate = p->drain_rate = 0;
}

// ETCP вызывает по тому же таймеру даже при полном прекращении ACK.
int adaptive_expire(struct bbr* b, uint32_t* cwnd, uint32_t* pace) {
    struct bbr_udp_probe* p = &b->udp;
    if (!p->deadline_tb) return 0;
    unsigned from = bbr_diagnostic_phase(b);
    uint32_t old = p->draining ? p->drain_cwnd : p->step_cwnd;
    steady(b);
    *pace = p->safe_rate;
    *cwnd = p->safe_cwnd;
    record(b, from, BBR_DIAG_FEEDBACK_TIMEOUT, old, *cwnd, 0);
    return 1;
}

// Расчётная часть окна. Успешная проба может подтвердить дополнительные байты при прежнем темпе.
static uint32_t model_window(const struct adaptive_path* u, const struct ETCP_LINK* link, uint32_t rate) {
    uint32_t mss = link->etcp->normalizer->frag_size;
    uint32_t base = maximum(link->bbr->udp.baseline_us, u->window_rtt_us);
    uint64_t us = (uint64_t)base + maximum(4000, u->hold_us) + clamp(2ULL*u->jitter_us, 0, base / 2);
    // BDP выражен в байтах линии. В окне ETCP зарезервированы только фрагменты DATA.
    uint64_t cost = (uint64_t)(mss + link->bbr->line_overhead) * 1000000;
    uint64_t packets = (rate * us + cost - 1) / cost;
    return clamp((packets + 1) * mss, mss, link->etcp->max_inflight);
}

static uint32_t window(const struct adaptive_path* u, const struct ETCP_LINK* link, uint32_t rate) {
    const struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t limit = link->etcp->max_inflight;
    // Удлинение оборота может объясняться очередью ACK. При прежнем темпе держим проверенные байты.
    // Для пробы темпа оставляем запас ещё на одно такое окно до следующего подтверждения.
    if (u->window_rtt_us) limit = clamp((rate > p->safe_rate ? 2ULL : 1ULL)*p->safe_cwnd, 0, limit);
    return clamp((uint64_t)model_window(u, link, rate) + u->extra, 0, limit);
}

// Шум измеряет штатный фильтр. Для короткой пробы границы берём из каждого свежего ACK.
static uint32_t span(const struct adaptive_path* u, const struct bbr_delivery_filter* f) {
    uint32_t low = f->spread_count < 5 ? 40000 : 15000;
    return clamp(8ULL*maximum(u->jitter_us, f->spread_us), low, 400000);
}

static void begin_round(struct adaptive_path* u, const struct bbr* b) {
    u->round = (struct adaptive_round){.queue_us=UINT32_MAX, .min_rtt_us=UINT32_MAX, .span_us=span(u, &b->delivery_filter)};
    if (!u->before) {
        u->queue_us = UINT32_MAX;
        u->round.startup = !u->stall_us;
    }
    u->epoch_tb = b->udp.started_tb;
    u->rise_us = 0;
    u->round.quick = u->policy == ADAPTIVE_SPEED && !u->stall_us;
    // Подтверждаем возросший RTT за полный оборот. Иначе попеременно видны пауза полного окна и пачка DATA после ACK.
    if (u->round.quick && u->candidate_us && !u->test_window) {
        u->round.quick = 0;
        u->round.span_us = clamp(u->candidate_us, u->round.span_us, 400000);
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive confirm RTT candidate_us=%u span_us=%u",
            b->link_id, u->candidate_us, u->round.span_us);
    }
    if (u->policy != ADAPTIVE_LATENCY || u->stall_us) return;

    // Собственная проба меняет прямую задержку и раздувает исторический разброс. Входим по ровным меткам,
    // у найденного предела допускаем мелкие колебания. После паузы или крупных скачков учимся заново.
    const struct adaptive_variation* v = &u->variation;
    if (v->count < 16 || 8*v->large >= v->count) {
        u->at_limit = 0;
        return;
    }
    if (!u->at_limit && 4*v->changes > v->count) return;
    u->round.span_us = clamp(8ULL*u->jitter_us, 15000, 400000);
    u->round.weight_pm = 1000;
    u->round.hypothesis_Bps = b->udp.safe_rate;
}

static void start_step(struct adaptive_path* u, struct ETCP_LINK* link, uint32_t rate, int drain, uint64_t start_tb) {
    struct bbr* b = link->bbr;
    struct bbr_udp_probe* p = &b->udp;
    p->started_tb = start_tb;
    p->draining = drain;
    b->mode = drain ? BBR_DRAIN : BBR_PROBE_BW;
    begin_round(u, b);
    uint32_t mss = link->etcp->normalizer->frag_size;
    uint32_t gap = maximum(u->gap_us, (1000000ULL*(mss + link->bbr->line_overhead) + rate-1) / rate);
    // При разгоне приёмник может начать группировать ACK. Закладываем это один раз при старте
    // пробы. Как только измерений достаточно, решение принимаем сразу.
    uint32_t group_us = !drain && !u->at_limit && u->policy == ADAPTIVE_LATENCY ? adaptive_ack_limit(p->baseline_us, 0) : 0;
    gap = maximum(gap, group_us);
    uint64_t horizon = maximum(u->round.span_us, 4*gap) + 2ULL*gap + u->feedback_us + 3ULL*u->jitter_us + 10000;
    p->deadline_tb = p->started_tb + (horizon + 99) / 100;
    u->round.need_tx = !drain;
    if (drain) {
        p->drain_rate = rate;
        p->drain_cwnd = window(u, link, rate);
        p->drain_tb = p->started_tb;
    } else {
        p->step_rate = rate;
        p->step_cwnd = window(u, link, rate);
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive step pace_Bps=%u span_us=%u gap_us=%u group_us=%u "
        "ack_us=%u noise_us=%u deadline_us=%llu",
        b->link_id, rate, u->round.span_us, gap, group_us, u->feedback_us, u->jitter_us, (unsigned long long)horizon);
}

// Старые DATA могут ограничить темп на время проверки, но не разогнать путь.
static uint32_t release_rate(const struct adaptive_path* u, uint32_t prior) {
    uint32_t peak = u->release.peak_Bps;
    return peak && peak < prior ? clamp(peak, 8000, prior) : prior;
}

// Разрешённые темп и окно на данном пути. После паузы первый ответ разрешает лишь короткую серию.
static void apply(const struct adaptive_path* u, struct ETCP_LINK* link, uint64_t seq) {
    struct bbr* b = link->bbr;
    const struct bbr_udp_probe* p = &b->udp;
    uint32_t input = link->bbr_model_cwnd;
    uint32_t pace = p->draining ? p->drain_rate : p->deadline_tb ? p->step_rate : p->safe_rate;
    uint32_t cwnd = p->draining ? p->drain_cwnd : p->deadline_tb ? p->step_cwnd : p->safe_cwnd;
    uint32_t target = cwnd;
    if (p->deadline_tb && u->rise_us && u->model != MODEL_STEP) {
        uint32_t rate = adaptive_rise_window_rate(u, p->safe_rate, pace);
        if (rate < pace) {
            uint32_t cap = window(u, link, rate);
            if (cap < cwnd) cwnd = cap;
            if (cwnd < target && b->cwnd_snapshot.model_cap != cwnd)
                DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive rise window base_Bps=%u target_Bps=%u window_Bps=%u DATA=%u->%u",
                    b->link_id, p->safe_rate, pace, rate, target, cwnd);
        }
        uint64_t elapsed = adaptive_progress(u, get_time_tb())/1000;
        if (u->round.weight_pm) pace = u->from_Bps + (uint64_t)(pace-u->from_Bps)*elapsed/u->rise_us;
        else pace = adaptive_ramp_rate(u->from_Bps, pace, u->rise_us, elapsed);
    }
    if (u->stall_us) {
        uint32_t mss = link->etcp->normalizer->frag_size;
        pace = release_rate(u, pace);
        // После первого точного ACK или закрытия всех DATA по ACK_TILL разрешаем короткую пробу.
        int silent = adaptive_waiting(u, link) && u->progress_us <= u->stall_us && !u->till_probe;
        cwnd = clamp(cwnd, mss, silent ? mss : u->credit);
        if (link->tx_stalled && !adaptive_waiting(u, link))
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive new RTO streak without confirmed silence prior_us=%llu new_us=%llu cap=%u",
                link->local_link_id, (unsigned long long)u->stall_us, (unsigned long long)link->tx_stalled_since_us, u->credit);
    }
    b->bw_hi[0] = (uint64_t)p->safe_rate*BW_UNIT/1000000;
    b->cwnd_snapshot = (struct bbr_cwnd_snapshot){input, target, target, cwnd, cwnd};
    if (b->on_cwnd_update) b->on_cwnd_update(b->cwnd_update_ctx, cwnd);
    if (input != cwnd || link->bbr_model_pacing != pace || b->diag_seq != seq || p->deadline_tb != link->forward_timer_tb)
        etcp_tx_apply_bbr_step(link, cwnd, pace, seq);
}

void adaptive_update_policy(struct ETCP_LINK* link) {
    struct adaptive_path* u = link->adaptive;
    if (!u || u->policy == path_policy(link)) return;
    struct bbr* b = link->bbr;
    uint64_t seq = b->diag_seq;
    u->policy = path_policy(link);
    u->next = (struct adaptive_growth){0};
    u->spacing = (struct adaptive_spacing){0};
    u->release = (struct adaptive_release){0};
    u->tail = (struct adaptive_tail){0};
    u->test_us = u->test_window = u->candidate_us = u->at_limit = u->refine = 0;
    u->before = u->prior_tx = u->low = 0;
    u->variation = (struct adaptive_variation){0};
    if (!b->udp.draining) {
        if (b->udp.deadline_tb) {
            steady(b);
            record(b, BBR_DIAG_CRUISE_PROBE, BBR_DIAG_RESET, link->bbr_model_cwnd, b->udp.safe_cwnd, 0);
        }
        b->udp.next_tb = 0;
        begin_round(u, b);
        apply(u, link, seq);
    }
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "[L%u] adaptive BBR switch mode=%s safe_Bps=%u draining=%u",
        b->link_id, u->policy == ADAPTIVE_SPEED ? "high-speed" : "low-latency", b->udp.safe_rate, b->udp.draining);
}

int adaptive_stall(struct adaptive_path* u, struct ETCP_LINK* link) {
    struct bbr* b = link->bbr;
    struct bbr_udp_probe* p = &b->udp;
    if (!link->tx_stalled || link->tx_stalled_since_us == u->stall_us) return 0;
    uint64_t now = get_time_us();
    // RTO уже учитывает оборот DATA. В непрерывном потоке ожидаем очередную точку с обычным интервалом и запасом на шум.
    // В начале серии, пока интервал не измерен, опираемся на RTT.
    uint64_t wait = (u->gap_us ? u->gap_us : p->baseline_us) + 2ULL*u->jitter_us;
    if (now < u->answer_us + wait) return 0;
    uint64_t seq = b->diag_seq;
    unsigned phase = bbr_diagnostic_phase(b);
    steady(b);
    u->stall_us = link->tx_stalled_since_us;
    u->tail = (struct adaptive_tail){0};
    u->variation = (struct adaptive_variation){0};
    u->stall_rto_us = etcp_tx_base_rto_us(link);
    u->data_check_us = 0;
    u->ordered_due_us = 0;
    u->check_interval_us = 5000;
    u->check_us = now + u->check_interval_us;
    u->credit = 4*link->etcp->normalizer->frag_size;
    u->till_probe = 0;
    u->prior_bytes = 0;
    u->spacing = (struct adaptive_spacing){0};
    u->release = (struct adaptive_release){0};
    u->recovered_bytes = 0;
    // После паузы направление или базовая задержка могли измениться. Сравниваем только свежие очереди.
    u->queue_us = UINT32_MAX;
    u->at_limit = 0;
    u->next = (struct adaptive_growth){0};
    u->low = u->before = u->prior_tx = 0;
    u->window_rtt_us = u->extra = u->test_window = u->test_us = u->candidate_us = 0;
    u->timing = (struct ETCP_ACK_TIMING){0};
    begin_round(u, b);
    if (phase != BBR_DIAG_CRUISE)
        record(b, phase, BBR_DIAG_FEEDBACK_TIMEOUT, link->bbr_model_cwnd, link->etcp->normalizer->frag_size, 0);
    apply(u, link, seq);
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive guard silence_us=%llu expected_us=%llu flight=%u cap=%u prior_Bps=%u",
        b->link_id, (unsigned long long)(now-u->answer_us), (unsigned long long)wait,
        link->inflight_bytes, link->inflight_lim_bytes, p->safe_rate);
    return 1;
}

/* Пустой ответ завершает молчание. Для удержания следующей DATA нужен реальный сдвиг очереди этого пути.
 * Первые ACK часто приходят пачкой, за ними возможен перерыв до следующего оборота на уже сузившемся канале. */
uint64_t adaptive_answer(struct adaptive_path* u, struct ETCP_LINK* link, const struct adaptive_group* g, int progress) {
    u->answer_us = get_time_us();
    uint64_t due = adaptive_order_due(u, g, link, u->answer_us);
    if (u->check_us) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive stop silence checks progress=%d till=%u queued=%u retry_due_us=%llu",
            link->local_link_id, progress, link->etcp->rx_ack_till, link->queued_retries, (unsigned long long)link->retry_due_us);
        u->check_us = 0;
        link->retry_probe = 0;
    }
    // ACK_TILL общий для соединения. На единственном пути требуем закрытия всех отправленных DATA
    // и сверяем границу с историей текущей эпохи. Более поздняя копия старой DATA могла быть лишней.
    // Это только допуск к пробе. Время точного ACK, темп и правила повтора остаются прежними.
    if (g->advanced && !g->count && !g->highest && u->policy == ADAPTIVE_LATENCY &&
        adaptive_waiting(u, link) && u->progress_us <= u->stall_us && !u->till_probe &&
        link->etcp->links == link && !link->next && !link->queued_retries && !link->etcp->input_wait_ack->count) {
        uint32_t till = link->etcp->rx_ack_till;
        const struct adaptive_original* last = &u->history[till % ADAPTIVE_TX_HISTORY];
        if (last->id && (last->id >> 16) == till && (last->tx.serial >> 32) == (link->tx_link_serial >> 32)) {
            u->till_probe = 1;
            apply(u, link, link->bbr->diag_seq);
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive probe after ACK_TILL=%u serial=%llu window=%u flight=%u",
                link->local_link_id, till, (unsigned long long)last->tx.serial, link->inflight_lim_bytes, link->inflight_bytes);
        }
    }
    // ACK новой попытки может уже открыть окно, пока ещё действует отложенный срок последней старой DATA.
    progress = progress && adaptive_waiting(u, link);
    if ((!progress && (!due || !link->retry_due_us)) || !link->queued_retries) return 0;
    uint32_t next = link->etcp->rx_ack_till + 1;
    struct INFLIGHT_PACKET* head = (struct INFLIGHT_PACKET*)queue_find_data_by_index(link->etcp->input_send_q, &next);
    if (!head || head->last_link != link) return 0;
    if (progress) {
        u->ordered_seq = next;
        u->ordered_due_us = u->answer_us + 2ULL * u->stall_rto_us;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive ordered progress wait_seq=%u deadline_us=%llu",
            link->local_link_id, next, (unsigned long long)u->ordered_due_us);
    }
    // Ускоряем только ожидание той же исходной попытки. Пустой ACK и дубль не открывают новый срок.
    if (!due || u->history[next % ADAPTIVE_TX_HISTORY].id != head->last_attempt_id) return 0;
    int ordered = u->ordered_due_us && u->ordered_seq == next && due < u->ordered_due_us;
    int pending = link->retry_due_us && due < link->retry_due_us;
    if (!ordered && !pending) return 0;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive earlier retry seq=%u serial=%llu highest=%llu age_us=%llu "
        "reorder_us=%u jitter_us=%u ordered_us=%llu pending_us=%llu due_us=%llu",
        link->local_link_id, next, (unsigned long long)u->order.missing, (unsigned long long)u->order.highest,
        (unsigned long long)(u->answer_us-u->order.since_us), u->order.reorder_us, u->jitter_us,
        (unsigned long long)u->ordered_due_us, (unsigned long long)link->retry_due_us, (unsigned long long)due);
    if (ordered) u->ordered_due_us = due;
    if (pending) etcp_tx_defer_retries(link, due);
    return due;
}

/* После списания всех попыток первая разрешённая DATA сама проверит связь.
 * Пока попытка в полёте, в тот же слот помещается лишь запрос ACK. Даже задержавшийся слот расходуется один раз. */
void adaptive_check_path(struct adaptive_path* u, struct ETCP_LINK* link) {
    if (u->ordered_due_us && !link->retry_due_us) {
        if (link->queued_retries && u->ordered_seq == link->etcp->rx_ack_till + 1 && get_time_us() < u->ordered_due_us)
            etcp_tx_defer_retries(link, u->ordered_due_us);
        u->ordered_due_us = 0;
    }
    if (!u->check_us) return;
    if ((!link->queued_retries && !link->inflight_packets) || !link->initialized || !link->link_status || link->policy_retiring) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive stop checks queued=%u flight=%u up=%u retiring=%u",
            link->local_link_id, link->queued_retries, link->inflight_packets, link->link_status, link->policy_retiring);
        u->check_us = 0;
        link->retry_probe = 0;
        return;
    }
    if (!link->queued_retries) return;
    // У повтора уже мог быть свой срок. До его проверки держим и новую DATA, сохраняя старое пробуждение.
    uint64_t now = get_time_us();
    if (!link->retry_due_us && now < u->check_us) etcp_tx_defer_retries(link, u->check_us);
    link->retry_probe = link->retry_due_us || link->inflight_packets || now < u->data_check_us;
}

void adaptive_check_sent(struct adaptive_path* u, struct ETCP_LINK* link, uint64_t sent_us, int data) {
    if (data) u->data_check_us = sent_us + 2ULL * u->stall_rto_us;
    if (u->check_interval_us < 20000) u->check_interval_us *= 2;
    u->check_us = sent_us + u->check_interval_us;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive silence check sent=%llu next_us=%llu interval_us=%u queued=%u flight=%u",
        link->local_link_id, (unsigned long long)sent_us, (unsigned long long)u->check_us, u->check_interval_us,
        link->queued_retries, link->inflight_packets);
    adaptive_check_path(u, link);
}

void adaptive_sent(struct adaptive_path* u, struct ETCP_LINK* link, uint32_t bytes, const struct ETCP_TX_ATTEMPT* attempt) {
    struct bbr* b = link->bbr;
    struct bbr_udp_probe* p = &b->udp;
    u->paid += bytes;
    if (attempt) {
        struct adaptive_original* a = &u->history[attempt->seq % ADAPTIVE_TX_HISTORY];
        *a = (struct adaptive_original){attempt->is_retry ? 0 : attempt->attempt_id,
            {attempt->link_serial, u->paid, bytes, link->inflight_lim_bytes, u->wait.elapsed[WAIT_WINDOW]}};
    }
    // Последняя DATA серии уже ушла. Время следующей отправки и окно считаем по рабочему темпу,
    // даже если все ACK серии потеряны. Таймер пробы ограничивает и незавершённую отправку.
    if (attempt && p->deadline_tb && u->round.train.first && attempt->link_serial - u->round.train.first == ADAPTIVE_TRAIN_PACKETS-1) {
        p->step_rate = p->safe_rate;
        p->step_cwnd = p->safe_cwnd;
        apply(u, link, b->diag_seq);
    }
    if (attempt && p->deadline_tb && u->rise_us && link->bbr_model_pacing != p->step_rate) apply(u, link, b->diag_seq);
    int train = u->next.kind == GROW_TRAIN;
    if (!attempt || p->deadline_tb || !(train || u->next.step_pm || u->test_window)) return;
    if (attempt->sent_at_us > u->progress_us + BBR_RX_HISTORY_US) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive discard pending growth after idle_us=%llu", b->link_id,
            (unsigned long long)(attempt->sent_at_us-u->progress_us));
        u->next = (struct adaptive_growth){0};
        u->before = u->low = u->test_window = u->test_us = u->prior_tx = 0;
        begin_round(u, b);
        return;
    }
    if (train && (attempt->is_app_limited || attempt->ll.len < link->etcp->normalizer->frag_size/2)) return;
    if (!attempt->is_retry) {
        uint32_t step_pm = u->next.step_pm, weight = u->next.weight_pm, rise = u->next.rise_us;
        int verify_limit = u->next.kind == GROW_VERIFY_LIMIT;
        uint64_t gain_pm = train ? 1000*ADAPTIVE_TRAIN_GAIN : 1000+step_pm;
        uint32_t rate = clamp((uint64_t)p->safe_rate * gain_pm / 1000, 1, UINT32_MAX);
        u->next = (struct adaptive_growth){0};
        u->first_serial = attempt->link_serial;
        start_step(u, link, rate, 0, attempt->sent_at_us / 100);
        u->round.verify_limit = verify_limit;
        if (train) {
            u->round.train = (struct adaptive_train){.first=attempt->link_serial, .rate=rate};
            uint32_t extra = (ADAPTIVE_TRAIN_PACKETS-1)*link->etcp->normalizer->frag_size;
            p->step_cwnd = clamp((uint64_t)p->safe_cwnd + extra, 0, link->etcp->max_inflight);
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive short train serial=%llu base=%u test=%u window=%u",
                b->link_id, (unsigned long long)attempt->link_serial, p->safe_rate, rate, p->step_cwnd);
        } else if (rise) {
            uint32_t frame = link->etcp->normalizer->frag_size + b->line_overhead;
            u->from_Bps = p->safe_rate;
            u->rise_tb = p->started_tb;
            u->progress_ns = 0;
            u->round.weight_pm = weight;
            u->rise_us = weight || u->at_limit ? rise : maximum(15000, u->feedback_us/2);
            p->deadline_tb += (u->rise_us + 99)/100;
            u->round.noise_us = clamp(2ULL*u->jitter_us, 200, 3000);
            uint32_t measure = adaptive_probe_span(u->round.noise_us, step_pm);
            if (measure > u->round.span_us) p->deadline_tb += (measure-u->round.span_us + 99)/100;
            u->round.span_us = measure;
            if (weight) p->deadline_tb += (ADAPTIVE_OBSERVE_US-measure)/100;
            if (u->at_limit && (uint64_t)frame*1000000 < (uint64_t)rate*u->rise_us) u->round.target_us = p->started_tb*100 + u->rise_us;
            u->round.hypothesis_Bps = p->safe_rate;
            u->round.response_us = u->feedback_us;
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive rise_us=%u at_limit=%d step_pm=%u noise_us=%u measure_us=%u "
                "trend_weight_pm=%u samples=%u changes=%u large=%u",
                b->link_id, u->rise_us, u->at_limit, step_pm, u->round.noise_us, measure,
                weight, u->variation.count, u->variation.changes, u->variation.large);
        }
        uint64_t seq = b->diag_seq;
        if (u->test_window) p->step_cwnd = u->test_window;
        unsigned reason = u->test_window ? BBR_DIAG_WINDOW_PROBE : BBR_DIAG_PHASE_CHANGE;
        u->test_window = 0;
        record(b, BBR_DIAG_CRUISE, reason, p->safe_cwnd, p->step_cwnd, u->before);
        apply(u, link, seq);
    }
}

// Без запаса у предела очередь от последней пробы может оставаться до конца передачи.
static uint32_t ceiling_rate(uint32_t rx) {
    return maximum(8000, (uint64_t)rx * 99 / 100);
}

// Первый ACK новых DATA закрывает замер, даже если последнюю старую DATA потеряли.
static void observe_tail(struct adaptive_tail* t, const struct adaptive_group* g, uint32_t id, uint64_t now) {
    if (now > t->round.first_us + BBR_RX_HISTORY_US) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive tail stale through=%llu", id, (unsigned long long)t->through);
        t->through = 0;
        return;
    }
    if (g->tail) {
        if (!g->tx.serial) return;
        t->sample = (struct adaptive_measurement){0};
        adaptive_measure(&t->round, g, &t->sample);
        if (g->tx.serial < t->through) return;
    } else if (!g->end.rx_point.time_us) return;

    const struct adaptive_measurement* m = &t->sample;
    const struct adaptive_delay_fit* f = &t->round.fit;
    uint32_t margin = maximum(t->round.noise_us, f->margin_us);
    struct adaptive_prediction q = adaptive_predict(m, margin);
    // Растянулась доставка того же объёма Ethernet и выросла прямая задержка по всей серии.
    // Одна поздняя метка для подтверждения очереди недостаточна.
    t->confirmed = m->paired_bytes && m->tx > m->rx && q.observed_us > margin && f->rise_us > margin;
    if (t->confirmed) {
        t->ceiling_Bps = m->rx;
        t->until_us = now + BBR_RX_HISTORY_US;
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive tail through=%llu intervals=%u paired_B=%llu TX_Bps=%u RX_Bps=%u "
        "expected_us=%llu observed_us=%llu rise_us=%u margin_us=%u confirmed=%d ceiling_Bps=%u",
        id, (unsigned long long)t->through, t->round.intervals, (unsigned long long)m->paired_bytes, m->tx, m->rx,
        (unsigned long long)q.expected_us, (unsigned long long)q.observed_us, f->rise_us, margin, t->confirmed, t->ceiling_Bps);
    t->through = 0;
}

// Подтверждение рабочего темпа в пределах уже измеренной полосы ещё не означает её расширения.
static int near_ceiling(const struct adaptive_path* u, uint32_t confirmed) {
    if (!u->at_limit || !u->tail.ceiling_Bps) return 0;
    const struct adaptive_round* r = &u->round;
    uint64_t span = r->last.time_us - r->first.time_us;
    // Учитываем как минимум половину малого шага (4%), при шуме — погрешность наклона.
    uint32_t limit = u->tail.ceiling_Bps;
    uint32_t diff = confirmed > limit ? confirmed-limit : limit-confirmed;
    return 100ULL*diff <= 2ULL*limit || (uint64_t)confirmed*r->fit.margin_us >= diff*span;
}

// Сохраняем профиль разгона и его срок, но делаем следующий замер по новым ACK.
static void continue_rise(struct adaptive_path* u, uint32_t capacity) {
    struct adaptive_round* r = &u->round;
    *r = (struct adaptive_round){.queue_us=UINT32_MAX, .min_rtt_us=UINT32_MAX, .span_us=r->span_us, .quick=1,
        .need_tx=1, .weight_pm=r->weight_pm, .noise_us=r->noise_us, .response_us=u->feedback_us, .brake_pm=r->brake_pm, .hypothesis_Bps=capacity};
}

// Продолжаем принятую пробу с текущей скорости. Только рост опоры даёт новый срок ожидания.
static void advance_rise(struct adaptive_path* u, struct ETCP_LINK* link, const struct adaptive_measurement* m, uint32_t confirmed) {
    struct bbr_udp_probe* p = &link->bbr->udp;
    uint32_t weight = u->round.weight_pm, current = link->bbr_model_pacing;
    if (confirmed > p->safe_rate) {
        if (u->window_rtt_us) p->safe_cwnd = p->step_cwnd;
        p->safe_rate = confirmed;
        p->safe_cwnd = window(u, link, confirmed);
        u->at_limit = near_ceiling(u, confirmed);
        struct adaptive_growth plan = adaptive_speed_growth(u, m, confirmed, 0, 1, weight);
        uint32_t target = clamp((uint64_t)confirmed * (1000 + plan.step_pm)/1000, current, UINT32_MAX);
        if (target > p->step_rate) {
            u->from_Bps = weight ? confirmed : current;
            u->rise_tb = get_time_tb();
            u->rise_us = weight ? plan.rise_us : 15000;
            u->progress_ns = weight && target > confirmed ? (uint64_t)u->rise_us*1000*(current-confirmed)/(target-confirmed) : 0;
            p->step_rate = target;
            p->step_cwnd = window(u, link, target);
        }
        uint64_t wait = u->feedback_us + 6ULL*u->gap_us + 2ULL*u->round.span_us + 20000;
        if (weight) wait += ADAPTIVE_OBSERVE_US;
        p->deadline_tb = get_time_tb() + wait/100;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive continuous base=%u current=%u target=%u weight_pm=%u",
            link->bbr->link_id, confirmed, current, p->step_rate, weight);
    }
    u->prior_tx = m->tx;
    u->before = m->rx;
    continue_rise(u, p->safe_rate);
}

// Уточнение слабого сигнала не двигает срок пробы. Явная перегрузка разбирается до входа сюда.
// NULL означает окончание пробы у предела. В остальных случаях оставляем действующий профиль и возвращаем причину.
static const char* refine_rise(struct adaptive_path* u, struct ETCP_LINK* link, const struct adaptive_measurement* m) {
    struct bbr_udp_probe* p = &link->bbr->udp;
    const struct adaptive_round* r = &u->round;
    uint32_t base = p->safe_rate, requested = p->step_rate;
    uint32_t margin = r->fit.margin_us ? r->fit.margin_us : r->noise_us;
    uint32_t slip = r->fit.rise_us;
    uint64_t span = r->last_us-r->first_us;
    uint32_t step = requested > base ? (uint64_t)(requested-base)*1000/base : 0;
    uint32_t need = clamp(2000ULL*margin/maximum(1, step), 15000, ADAPTIVE_OBSERVE_US);
    int wait = get_time_tb()+50 < p->deadline_tb;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive refine points=%u span_us=%llu need_us=%u rise_us=%u margin_us=%u sigma_us=%u",
        link->bbr->link_id, r->fit.count, (unsigned long long)span, need, slip, margin, r->fit.sigma_us);
    if (wait && slip <= margin && span < need) return "flow-extend";
    // На коротком участке джиттер бывает почти линейным. Если очередь ещё опускалась до нуля,
    // проверяем слабый наклон по следующей части той же серии, максимум за один оборот обратной связи.
    if (wait && !u->at_limit && slip > margin) {
        if (slip < 2ULL*margin && span < 2ULL*need) return "flow-verify";
        // Сравниваем с фоновым шумом нижнюю границу роста, как при расчёте торможения.
        if (m->paired_bytes && m->tx > m->rx && !r->queue_us && slip - margin <= r->noise_us &&
            span < r->response_us && span < ADAPTIVE_OBSERVE_US) return "flow-noise";
    }
    uint32_t confirmed = m->tx < m->rx ? m->tx : m->rx;
    if (confirmed > link->bbr_model_pacing) confirmed = link->bbr_model_pacing;
    if (slip > margin && m->tx > m->rx) {
        if (m->rx > base) p->safe_rate = maximum(base, ceiling_rate(m->rx < requested ? m->rx : requested));
        else if (r->queue_us != UINT32_MAX && r->queue_us > 2000ULL+u->jitter_us) p->safe_rate = ceiling_rate(m->rx);
        return NULL;
    }
    if (confirmed <= base) return wait && !u->at_limit ? "flow-observe" : NULL;
    if (u->at_limit && 2ULL*(confirmed-base) < requested-base) return NULL;
    if (!u->at_limit && 2ULL*slip < margin) confirmed = m->tx < link->bbr_model_pacing ? m->tx : link->bbr_model_pacing;
    advance_rise(u, link, m, confirmed);
    return "flow-rise";
}

// Тормозим до 80% новой опоры как при обычном перегрузе, так и при резком падении полосы.
static void start_drain(struct adaptive_path* u, struct ETCP_LINK* link, uint32_t rx) {
    struct bbr_udp_probe* p = &link->bbr->udp;
    if (rx < p->safe_rate) p->safe_rate = maximum(8000, rx);
    u->extra = u->candidate_us = u->test_us = 0;
    u->spacing = (struct adaptive_spacing){0};
    steady(link->bbr);
    start_step(u, link, p->safe_rate * 4ULL / 5, 1, get_time_tb());
}

// Один законченный раунд даёт одно решение. Данные о более поздних отправках в нём не участвуют.
static const char* decide(struct adaptive_path* u, struct ETCP_LINK* link, struct adaptive_decision* out, uint32_t old_window) {
    const struct adaptive_measurement* m = &out->sample;
    struct bbr* b = link->bbr;
    struct bbr_udp_probe* p = &b->udp;
    struct adaptive_round* r = &u->round;
    unsigned phase = bbr_diagnostic_phase(b);
    uint32_t base = p->safe_rate, requested = p->step_rate;
    uint32_t tx = m->tx, rx = m->rx;
    int busy = m->busy;
    int growing = phase == BBR_DIAG_CRUISE_PROBE;
    int latency = u->policy == ADAPTIVE_LATENCY;
    uint32_t budget = latency ? 4000 : ADAPTIVE_SPEED_QUEUE_US;
    int queued = r->queue_us != UINT32_MAX && r->queue_us > (uint64_t)budget + u->jitter_us;
    int rising = queued && r->queue_us > (uint64_t)u->queue_us + 2000 + u->jitter_us;
    uint32_t series = (uint64_t)r->peak_Bps * 96/100;
    int deficit = busy && 3ULL*rx < 2ULL*base;
    unsigned reason = BBR_DIAG_FLAT_BW;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive round %s load_B=%llu/%llu intervals=%u base=%u TX=%u RX=%u prior=%u q_us=%u prev=%u "
        "rising=%d low=%d tx_us=%llu rx_us=%llu limited=%u paired=%d", b->link_id, bbr_diag_phase_name(phase),
        (unsigned long long)r->loaded, (unsigned long long)r->acked, r->intervals, base, tx, rx, u->before, r->queue_us, u->queue_us,
        rising, deficit, (unsigned long long)m->tx_us, (unsigned long long)m->rx_us, r->limited, !!m->paired_bytes);
    if (r->queue_us != UINT32_MAX) u->queue_us = r->queue_us;
    struct ETCP_ACK_TREND trend;
    int paired = etcp_ack_timing_trend(&u->timing, &link->ack_timing, BBR_RX_HISTORY_US, ETCP_ACK_CLOCK_DRIFT_PPM, &trend);
    u->timing = link->ack_timing;
    uint32_t noise = maximum(2000, u->jitter_us) + trend.clock_error_us;
    int reverse = paired && trend.backward_delta_us > noise && trend.forward_delta_us <= noise;
    int stable = r->min_rtt_us != UINT32_MAX && r->max_rtt_us - r->min_rtt_us < maximum(10000, r->min_rtt_us/4);
    int low_jitter = u->jitter_us < 1200;
    int clean = !latency && m->tx_us && !reverse && (!u->before || low_jitter) && r->min_rtt_us != UINT32_MAX &&
        (uint64_t)r->max_rtt_us <= r->min_rtt_us + maximum(1500, m->rx_us/32) && 100ULL*rx >= 96ULL*tx;
    // У обеих границ есть разброс. Ограничиваем поправку одним базовым RTT,
    // иначе растущая очередь сама поднимает оценку джиттера и скрывает перегрузку.
    uint32_t jitter_margin = clamp(2ULL*u->jitter_us, 0, p->baseline_us);
    uint32_t stretch_us = maximum(10000, maximum(r->min_rtt_us/2, jitter_margin));
    int stretched = m->tx_us && m->rx_us > m->tx_us + stretch_us;
    int limited = m->tx_us && m->window_us > m->tx_us/10 && tx < base*95ULL/100;
    // При неполной подаче RX может быть намного ниже опоры. Проверяем, отстал ли он и от фактического TX.
    int lag = deficit && 3ULL*rx < 2ULL*tx;
    // В паре одинакового объёма отставание должно быть видно и по времени,
    // иначе разницу скоростей мог дать размер первой и последней DATA.
    int repeated_lag = u->low && !limited && (!m->paired_bytes || 4ULL*m->tx_us < 3ULL*m->rx_us);
    // В начале скачка RTT отдельная пачка видео может занять весь короткий замер.
    // При неполной подаче и пустой прямой очереди ждём подтверждения отставания.
    int low_input = latency && tx && 100ULL*tx < 95ULL*base;
    int low_without_queue = low_input && r->queue_us != UINT32_MAX && !queued;
    int overload = lag && ((stretched && !low_without_queue) || repeated_lag);
    if (deficit && stretched && !overload)
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive defer overload with low TX=%u RX=%u base_Bps=%u", b->link_id, tx, rx, base);
    // Проверяем ступень задержки под малой подачей. Два независимых раунда с одним минимумом.
    int longer = busy && stable && !reverse && !rising && !stretched && r->min_rtt_us > p->baseline_us + 10000ULL &&
        (limited || u->stall_us || (r->limited && deficit)) && tx && 10ULL*rx >= 9ULL*tx;
    int repeated = longer && u->candidate_us && r->min_rtt_us + (uint64_t)noise >= u->candidate_us &&
        r->min_rtt_us <= (uint64_t)u->candidate_us + noise;
    u->candidate_us = longer ? r->min_rtt_us : 0;
    // На шумном пути берём погрешность по разбросу прямой задержки относительно длительности выборки.
    uint32_t spread = b->delivery_filter.spread_us;
    int precise_latency = latency && r->fit.margin_us && m->paired_bytes && m->tx_us;
    if (precise_latency) spread = r->fit.margin_us;
    else if (clean && spread > 1500) spread = 1500;
    u->error_Bps = clamp((uint64_t)rx * spread / (2*m->rx_us), 0, UINT32_MAX);
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive TX_before=%u RX_before=%u TX=%u RX=%u error_Bps=%u window_us=%llu "
        "forward_us=%lld backward_us=%lld reverse=%d stretched=%d", b->link_id, u->prior_tx, u->before, tx, rx, u->error_Bps,
        (unsigned long long)m->window_us, (long long)trend.forward_delta_us, (long long)trend.backward_delta_us, reverse, stretched);
    u->next = (struct adaptive_growth){0};
    u->test_window = 0;

    // После паузы ACK проба может подтвердить запас окна на временно длинном пути.
    // Если рабочий темп уже достигнут, а на прямом пути осталась очередь, убираем запас сверх BDP.
    if (latency && u->extra && busy && queued && low_jitter && !reverse && 100ULL*tx >= 95ULL*base) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive retire window extra_B=%u queue_us=%u TX=%u base_Bps=%u",
            b->link_id, u->extra, r->queue_us, tx, base);
        u->extra = 0;
    }

    // На пологом спаде прирост очереди за раунд может никогда не достичь порога rising.
    // Доверяем RX только под нагрузкой при фактической подаче вблизи опоры. Проверка окна идёт своим путём.
    int slower = precise_latency && tx > rx && m->rx_us > m->tx_us + r->fit.margin_us && r->fit.rise_us > r->fit.margin_us;
    // После джиттера минимум пути может остаться ниже текущей задержки. Между началами TX оплачен
    // первый пакет, между RX принят последний. Если последний короче, RX окажется ниже TX даже на
    // свободном пути. Проверяем, достигла ли подача опоры на том же объёме без поправки на размер.
    int below = queued && rx < base && tx >= base;
    if (latency && below && m->paired_bytes && m->paired_tx < base) {
        uint64_t raw = r->last_us - r->first_us;
        uint32_t margin = precise_latency ? r->fit.margin_us : noise;
        below = m->rx_us > raw + margin;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive queue check TX=%u RX=%u base=%u raw_us=%llu model_us=%llu "
            "rx_us=%llu margin_us=%u paired_B=%llu below=%d", b->link_id, tx, rx, base, (unsigned long long)raw,
            (unsigned long long)m->tx_us, (unsigned long long)m->rx_us, margin, (unsigned long long)m->paired_bytes, below);
    }
    int falling = 0;
    // При плавном сужении окно уже может ограничивать TX. В High Speed проверяем и этот случай:
    // RX остаётся в пределах 10% опоры, но отстаёт от фактического TX и есть прямая очередь.
    if (busy && !reverse && !overload && !rising && m->paired_bytes && (100ULL*tx >= 95ULL*base || (!latency && limited))) {
        if (latency) {
            // При завышенной опоре обычная подача упирается в окно. Если его расширение довело TX
            // до опоры, а RX отстал и очередь осталась, повторять ту же пробу окна бессмысленно.
            if (growing && requested == base)
                falling = below && low_jitter && m->rx_us > r->last_us - r->first_us + noise;
            else falling = precise_latency && (slower || below);
        } else {
            // На узкой линии даже один интервал между группами ACK выглядит как заметная очередь.
            uint64_t margin = maximum(2000, u->gap_us) + (uint64_t)u->jitter_us;
            falling = !growing && u->at_limit && stable && low_jitter && r->queue_us != UINT32_MAX && r->queue_us > margin &&
                10ULL*rx >= 9ULL*base && rx < ceiling_rate(base) && tx > rx;
        }
    }
    int quiet = !reverse && stable && (uint64_t)r->max_rtt_us <= r->min_rtt_us + 3000ULL &&
        (low_jitter || (u->gap_us > 8000 && u->jitter_us < u->gap_us));
    struct adaptive_prediction q = adaptive_predict(m, r->noise_us);
    out->prediction = q;
    out->trend = paired;
    out->forward_us = trend.forward_delta_us;
    out->backward_us = trend.backward_delta_us;
    out->reverse = reverse;
    out->rising = rising;
    out->overload = overload;
    out->clean = clean;
    const char* action = NULL;
    int delay_limit = 0;
    if (u->rise_us && busy && !r->weight_pm) {
        int forecast = u->model == MODEL_FORECAST || (u->model == MODEL_AUTO && !u->at_limit);
        out->forecast = forecast;
        u->predictions += forecast && q.fit != ADAPTIVE_UNKNOWN;
        u->matches += forecast && q.fit == ADAPTIVE_MATCH;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive prediction capacity=%u TX=%u RX=%u expected_us=%llu observed_us=%llu "
            "noise_us=%u fit=%u forecast=%d brake_pm=%u", b->link_id, r->hypothesis_Bps, tx, rx,
            (unsigned long long)q.expected_us, (unsigned long long)q.observed_us, r->noise_us, q.fit, forecast, r->brake_pm);
        delay_limit = !forecast && q.observed_us > r->noise_us;
        if (!u->at_limit && !overload && !rising && q.observed_us <= r->noise_us && r->last_us < p->started_tb*100 + u->rise_us &&
            tx < requested && !limited) return "await-ramp";
        if (!delay_limit && (q.fit == ADAPTIVE_ABOVE || q.fit == ADAPTIVE_BELOW) && !rising && !overload) {
            // Следующий отрезок должен подтвердить ту же пропускную способность. Срок пробы остаётся исходным.
            continue_rise(u, rx);
            return "recheck-forecast";
        }
    }
    if (u->stall_us) {
        action = "recovery";
        // Если подачу сдерживает собственное окно, проверяем путь дальше по мере подтверждения новых DATA.
        int slow = (rising && !stable) || stretched || r->min_rtt_us > 4ULL*b->min_rtt_us;
        // Пока ACK возвращались, источник мог уже опустошить очередь. В пробе по ACK_TILL
        // проверяем растяжение одного объёма DATA вместе с ростом прямой задержки и очередью у пира.
        int backlog = u->till_probe && stretched && m->paired_bytes && queued && paired && trend.forward_delta_us > noise;
        if (!link->tx_stalled && (backlog || (busy && (slow || u->credit >= window(u, link, base))))) {
            // После паузы малое окно само снижает TX. Если тот же объём пришёл без растяжения,
            // проверяем оборот по обычным правилам, сохраняя темп до следующего измерения.
            int on_time = (longer || (latency && !lag)) && m->rx_us <= m->tx_us + noise;
            int window_wait = limited && m->paired_bytes && m->window_us > m->tx_us/2 &&
                (on_time || (low_without_queue && !overload && r->min_rtt_us <= 4ULL*b->min_rtt_us));
            // Скачок минимума между раундами возможен и без ожидания окна. Если внутри раунда
            // RX успел за неполной подачей, он измерил спрос источника, а не предел линии.
            int timely = low_input && m->paired_bytes && on_time && !backlog && r->min_rtt_us <= 4ULL*b->min_rtt_us;
            if (slow && !window_wait && !timely) p->safe_rate = clamp(rx, 8000, base);
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive recovery elapsed_us=%llu credit=%u slow=%d busy=%d backlog=%d "
                "window_wait=%d timely=%d prior=%u TX=%u RX=%u new_Bps=%u", b->link_id, (unsigned long long)(get_time_us()-u->stall_us),
                u->credit, slow, busy, backlog, window_wait, timely, base, tx, rx, p->safe_rate);
            u->stall_us = 0;
            if (repeated && !slow) {
                // Проверяем новую задержку после восстановления при прежней ставке.
                u->test_us = r->min_rtt_us;
                u->test_window = clamp(2ULL*window(u, link, base), 0, link->etcp->max_inflight);
                if (u->test_window <= window(u, link, base)) u->test_us = u->test_window = 0;
            }
        }
    } else if (p->draining) {
        steady(b);
        reason = BBR_DIAG_DRAINED;
    } else if (falling) {
        steady(b);
        u->test_us = 0;
        p->safe_rate = latency ? clamp((uint64_t)rx * 98/100, 8000, maximum(base, requested)) : ceiling_rate(rx);
        u->at_limit = 1;
        p->next_tb = get_time_tb() + (u->feedback_us + 99ULL)/100;
        reason = BBR_DIAG_FORWARD_QUEUE;
        action = latency ? "latency-limit" : limited ? "window-falling" : "falling-limit";
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive %s TX=%u RX=%u rise_us=%u margin_us=%u queue_us=%u safe_Bps=%u",
            b->link_id, action, tx, rx, r->fit.rise_us, r->fit.margin_us, r->queue_us, p->safe_rate);
    } else if (growing && u->rise_us && busy && !rising && !overload && r->weight_pm && m->tx_us && r->fit.count >= 3) {
        action = refine_rise(u, link, m);
        if (action) return action;
        action = r->fit.rise_us > r->fit.margin_us && tx > rx ? "flow-brake" : "flow-uncertain";
        steady(b);
        u->at_limit = 1;
        p->next_tb = get_time_tb() + maximum(250000, 2*u->feedback_us)/100;
        reason = BBR_DIAG_FLAT_BW;
    } else if (growing && u->rise_us && !r->weight_pm && busy && (delay_limit || q.fit == ADAPTIVE_MATCH)) {
        // При нехватке подачи сама проба не достигла рабочего темпа. Если очередь успевает опустеть,
        // локальное растяжение одной серии завершает пробу, но не снижает уже подтверждённую скорость.
        int underfed = delay_limit && !overload && !stretched && 100ULL*tx < 95ULL*base &&
            r->queue_us != UINT32_MAX && r->queue_us <= 2000ULL + u->jitter_us;
        action = underfed ? "low-tx" : delay_limit ? "delay-limit" : "forecast-match";
        steady(b);
        if (!underfed) p->safe_rate = ceiling_rate(rx);
        u->at_limit = 1;
        p->next_tb = get_time_tb() + maximum(250000, 2*u->feedback_us)/100;
        reason = BBR_DIAG_FLAT_BW;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive %s TX=%u RX=%u safe=%u base=%u queue_us=%u",
            b->link_id, action, tx, rx, p->safe_rate, base, r->queue_us);
    } else if (growing && u->rise_us && !r->weight_pm && !u->at_limit && (clean || (quiet && q.fit == ADAPTIVE_FREE)) && busy &&
               !rising && 100ULL*rx >= 99ULL*tx && m->rx_us <= m->tx_us + 300 && m->window_us < m->tx_us/10) {
        uint32_t confirmed = tx < rx ? tx : rx;
        if (confirmed > link->bbr_model_pacing) confirmed = link->bbr_model_pacing;
        advance_rise(u, link, m, confirmed);
        return confirmed > base ? "continue-rise" : "await-gain";
    } else if (busy && (rising || (overload && !reverse))) {
        u->at_limit = !latency || precise_latency;
        // При открытии окна после паузы границы замера могут включать ожидание старого окна.
        // Если подача в основном ждала окна, а тот же объём пришёл без растяжения, RX не доказывает
        // снижения полосы. Разгружаем очередь, сохраняя прежнюю опору до следующей выборки.
        int held = latency && deficit && !lag && m->paired_bytes && m->window_us > m->tx_us/2 && m->rx_us <= m->tx_us + noise;
        // В раунде с паузой источника подача может быть значительно ниже опоры и без ожидания окна.
        // Реагируем на рост задержки разгрузкой. Для смены опоры нужно отставание от фактической подачи.
        int sparse = low_input && r->loaded < r->acked && m->paired_bytes && !overload;
        if (held || sparse) {
            action = held ? "window-drain" : "low-tx-drain";
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive %s wait_us=%llu TX=%u RX=%u keep_Bps=%u",
                b->link_id, action, (unsigned long long)m->window_us, tx, rx, base);
        }
        start_drain(u, link, held || sparse ? base : rx);
        reason = BBR_DIAG_FORWARD_QUEUE;
    } else if (growing) {
        steady(b);
        if (requested == base) {
            // Отдельно проверяем окно, не повышая темп. Без подтверждения возвращается прежняя опора.
            // Если за время пробы путь укоротился, прирост RX не подтверждает окно для прежнего RTT.
            int shorter = (uint64_t)r->min_rtt_us + maximum(10000, noise) < u->test_us;
            if (shorter)
                DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive window probe outdated RTT_us=%u->%u", b->link_id, u->test_us, r->min_rtt_us);
            if (busy && !shorter && !reverse && !stretched && tx > u->prior_tx && rx > (uint64_t)u->before + u->error_Bps &&
                p->step_cwnd > p->safe_cwnd) {
                // Прирост RX подтверждает только проверенное окно. Постоянная очередь ACK тоже увеличивает RTT.
                // Заново вычитаем расчётную часть, поскольку jitter и стоимость фрагмента могли измениться.
                if (u->test_us) u->window_rtt_us = u->test_us;
                uint32_t model = model_window(u, link, base);
                u->extra = p->step_cwnd > model ? p->step_cwnd - model : 0;
                DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive window accepted base_us=%u candidate_us=%u "
                    "prior=%u tested=%u model=%u extra=%u RX_Bps=%u->%u",
                    b->link_id, p->baseline_us, u->test_us, p->safe_cwnd, p->step_cwnd, model, u->extra, u->before, rx);
                reason = BBR_DIAG_WINDOW_ACCEPTED;
                // Если на длинном пути уже выбрали рабочий темп, пробуем прибавку со следующей DATA.
                // Дополнительный раунд на том же темпе дублировал бы замер.
                if (100ULL*tx >= 95ULL*base) {
                    if (latency) u->next = adaptive_latency_growth(u, m, base, requested);
                    else if (u->window_rtt_us && 100ULL*rx >= 95ULL*base)
                        u->next = adaptive_speed_growth(u, m, base, 0, clean, adaptive_delay_weight(u, u->window_rtt_us));
                }
            } else {
                action = "window-rejected";
                p->next_tb = get_time_tb() + maximum(100000, 2*u->feedback_us)/100;
            }
            u->test_us = u->candidate_us = 0;
        } else {
            // Если приём на прошлом интервале обогнал подачу, в него попали и более ранние DATA.
            // Сравниваем с той скоростью, которую отправитель мог поддерживать в этом интервале.
            uint32_t prior_rx = u->before > u->prior_tx ? u->prior_tx : u->before;
            uint32_t prior_tx = u->prior_tx;
            // После ограничения окном возврат на уже проверенный темп ещё не доказывает расширение полосы.
            if (!latency && u->at_limit && prior_rx) {
                prior_tx = maximum(prior_tx, base);
                prior_rx = maximum(prior_rx, base);
            }
            reason = adaptive_gain(m, base, requested, prior_tx, prior_rx, u->error_Bps);
            if (clean && u->rise_us && tx > base && rx > base && 100ULL*tx >= 98ULL*requested && 100ULL*rx >= 98ULL*requested && busy)
                reason = BBR_DIAG_PROBE_ACCEPTED;
            if (u->at_limit && u->rise_us && clean && (m->rx_us > m->tx_us + 100 || 100ULL*rx < 99ULL*tx))
                reason = BBR_DIAG_NOISY;
            if (reason == BBR_DIAG_PROBE_ACCEPTED) {
                p->safe_rate = tx < requested ? tx : requested;
                if ((!latency || precise_latency) && rx < p->safe_rate && rx > base) p->safe_rate = rx;
                // Доставка выросла, но отстала от подачи. Следующую пробу планируем по правилам проверки предела.
                int partial = !latency && m->paired_bytes && m->rx_us > m->tx_us + noise && tx > (uint64_t)rx + u->error_Bps;
                if (partial)
                    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive partial gain TX=%u RX=%u rise_us=%llu noise_us=%u",
                        b->link_id, tx, rx, (unsigned long long)(m->rx_us-m->tx_us), noise);
                u->at_limit = latency ? (precise_latency && u->at_limit) : partial || r->verify_limit || near_ceiling(u, p->safe_rate);
                if (latency) u->next = adaptive_latency_growth(u, m, base, requested);
                else u->next = adaptive_speed_growth(u, m, base, u->at_limit ? 0 : requested, clean,
                    adaptive_delay_weight(u, maximum(p->baseline_us, u->window_rtt_us)));
            } else {
                if (busy && !latency && (reason == BBR_DIAG_FLAT_BW || (u->rise_us && tx > base && rx < tx))) u->at_limit = 1;
                if (busy && precise_latency && tx > base && rx < tx && (queued || slower)) u->at_limit = 1;
                if (reason == BBR_DIAG_FLAT_BW || (u->at_limit && u->rise_us))
                    p->next_tb = get_time_tb() + maximum(100000, 2*u->feedback_us)/100;
                // Доставка перестала расти под нагрузкой. На ровном пути оставляем тот же запас, что при совпадении прогноза.
                if (reason == BBR_DIAG_FLAT_BW && r->queue_us != UINT32_MAX && !reverse) {
                    // Доставка и рабочий темп различаются в пределах запаса. Снижение считаем от RX, не накапливая его от пробы к пробе.
                    int plateau = rx >= ceiling_rate(base) && ceiling_rate(rx) < base;
                    if (!latency && stable && low_jitter && plateau && r->queue_us > 2000 + u->jitter_us) {
                        p->safe_rate = ceiling_rate(rx);
                        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive flat RX=%u safe=%u queue_us=%u", b->link_id, rx, p->safe_rate, r->queue_us);
                    } else if (below) p->safe_rate = maximum(8000, rx);
                }
            }
        }
    } else if (latency && series > base && tx && 10ULL*tx < 9ULL*base && !u->at_limit && !p->deadline_tb &&
               (!u->repeat_ack_us || u->progress_us - u->repeat_ack_us >= BBR_RX_HISTORY_US) &&
               !queued && !reverse && r->max_rtt_us && u->jitter_us < budget && get_time_tb() >= p->next_tb &&
               maximum(r->max_rtt_us, link->data_rtt_us) <= (uint64_t)p->baseline_us + budget + u->jitter_us) {
        // Паузы между кадрами занижают средний TX. Серия уже прошла в обеих точках измерения.
        // Оставляем 4% запаса и прибавляем не более 1/8 за оборот, чтобы успеть увидеть рост RTT.
        p->safe_rate = clamp(9ULL*base/8, base, series);
        p->next_tb = get_time_tb() + (u->feedback_us + 99ULL)/100;
        action = "series-gain";
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive short series mean_Bps=%u peak_Bps=%u base_Bps=%u safe_Bps=%u "
            "max_rtt_us=%u srtt_us=%u baseline_us=%u", b->link_id, tx, r->peak_Bps, base, p->safe_rate,
            r->max_rtt_us, link->data_rtt_us, p->baseline_us);
    } else if (busy && tx && get_time_tb() >= p->next_tb) {
        u->test_us = 0;
        uint32_t mss = link->etcp->normalizer->frag_size;
        uint32_t current = window(u, link, base);
        // High Speed может сразу проверить темп при выросшем окне. Для видео важнее проверить запас на нерегулярную подачу.
        int expanded = !latency && r->tx_begin.window_bytes && r->tx_begin.window_bytes < current;
        if (limited && expanded)
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive wait measured before window growth bytes=%u->%u",
                b->link_id, r->tx_begin.window_bytes, current);
        int probe_window = limited && !expanded && !longer && !reverse && !stretched && u->extra < current/4;
        if (current < link->etcp->max_inflight && (repeated || probe_window)) {
            u->test_us = longer ? r->min_rtt_us : 0;
            uint64_t add = longer ? (uint64_t)base * (u->test_us-p->baseline_us) / 1000000 * mss / (mss + b->line_overhead)
                                  : maximum(mss, current/8);
            u->test_window = clamp((uint64_t)current + maximum(mss, clamp(add, 0, current)), mss, link->etcp->max_inflight);
        } else if (!longer && !deficit) {
            if (!latency && !u->before && m->tx_us && m->rx_us > m->tx_us + 1000 && stable) u->at_limit = 1;
            int precise = clean || (u->at_limit && quiet) || (!u->before && stable && !reverse);
            u->next = latency ? adaptive_latency_growth(u, m, base, 0) :
                                adaptive_speed_growth(u, m, base, 0, precise, adaptive_delay_weight(u, maximum(p->baseline_us, u->window_rtt_us)));
        }
    } else if (!busy && clean && !u->at_limit && u->model == MODEL_AUTO && p->baseline_us >= 100000 &&
               u->variation.count >= 16 && u->variation.changes <= u->variation.count/4 && 10ULL*tx < 9ULL*base) {
        // После редких DATA можно начать измерение сразу при появлении очереди. Даже если
        // свободной полосы нет, лишние кадры должны занимать до 50 мс на рабочей скорости.
        uint32_t frame = link->etcp->normalizer->frag_size + b->line_overhead;
        if (1000000ULL*(ADAPTIVE_TRAIN_PACKETS-1)*frame <= 50000ULL*base) u->next.kind = GROW_TRAIN;
    }
    if (u->next.step_pm && u->refine && !growing && !u->at_limit) {
        u->next.step_pm /= 2;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive refine next step_pm=%u after partial delivery", b->link_id, u->next.step_pm);
    }
    if (growing || p->draining || !busy || u->next.step_pm || u->stall_us)
        u->refine = growing && requested > base && reason == BBR_DIAG_FLAT_BW && !reverse && !stretched &&
            tx > base && rx > (uint64_t)base + u->error_Bps && rx > (uint64_t)u->before + u->error_Bps;
    u->low = lag && u->before && !p->draining && phase != BBR_DIAG_DRAIN && !u->stall_us;
    u->prior_tx = tx;
    u->before = rx;
    if (u->window_rtt_us && growing && p->safe_rate > base) p->safe_cwnd = p->step_cwnd;
    uint32_t target = window(u, link, p->safe_rate);
    // Решение отдельной пробы окна имеет приоритет перед пересчётом по новым измерениям.
    if (reason == BBR_DIAG_WINDOW_ACCEPTED) {
        p->safe_cwnd = p->step_cwnd;
    } else if (growing && requested == base && !p->draining) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive window rejected prior=%u tested=%u RX_Bps=%u",
            b->link_id, p->safe_cwnd, p->step_cwnd, rx);
    } else if (target > p->safe_cwnd && (!busy || (deficit && !limited && !stable && !growing))) {
        // Редкие DATA и слабая доставка при скачущем RTT без ожидания окна не подтверждают большой BDP.
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive window held busy=%d TX_Bps=%u RX_Bps=%u base_us=%u prior=%u model=%u",
            b->link_id, busy, tx, rx, p->baseline_us, p->safe_cwnd, target);
    } else if (!latency && u->low && 3ULL*rx < tx && p->safe_rate == base && p->safe_cwnd && target > p->safe_cwnd) {
        // При резком спаде растущий RTT выглядит как джиттер. Не открываем окно за счёт этого разброса.
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive defer window TX=%u RX=%u jitter_us=%u keep=%u target=%u",
            b->link_id, tx, rx, u->jitter_us, p->safe_cwnd, target);
    } else p->safe_cwnd = target;
    if (phase != bbr_diagnostic_phase(b))
        record(b, phase, reason, old_window, p->draining ? p->drain_cwnd : p->safe_cwnd, rx);
    begin_round(u, b);
    if (action) return action;
    if (growing || phase == BBR_DIAG_DRAIN || p->draining) return bbr_diag_reason_name(reason);
    if (u->next.step_pm || u->test_window) return u->test_window ? "plan-window" : "plan-rise";
    if (!busy || !tx) return busy ? "no-tx" : "no-demand";
    return longer ? "check-baseline" : deficit ? "low-delivery" : "wait-next";
}

const char* adaptive_ack(struct adaptive_path* u, struct ETCP_LINK* link, const struct adaptive_group* g, struct adaptive_decision* out) {
    struct bbr* b = link->bbr;
    struct bbr_udp_probe* p = &b->udp;
    uint32_t input = link->bbr_model_cwnd;
    uint64_t seq = b->diag_seq;
    // Первый ответ разрешает только короткую серию. Дальше возвращаем место по точным ACK.
    if (adaptive_waiting(u, link) && u->progress_us > u->stall_us) {
        int clean = g->highest && !u->order.missing && g->timely && g->timely == g->delivered;
        u->prior_bytes = clean ? u->prior_bytes + g->timely : 0;
        if (g->highest && g->delivered) {
            u->credit = clamp((uint64_t)u->credit + g->delivered, 0, link->etcp->max_inflight);
            // Обычный RTT у серии старых DATA без дыр похож на потерю ACK. Возвращаем окно,
            // но до проверки новых DATA не завершаем восстановление и не меняем темп.
            if (u->credit < p->safe_cwnd && u->prior_bytes >= 3*link->etcp->normalizer->frag_size) {
                DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive pre-stall ACKs timely_B=%u credit=%u->%u",
                    b->link_id, u->prior_bytes, u->credit, p->safe_cwnd);
                u->credit = p->safe_cwnd;
            }
        }
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive released DATA during pause bytes=%u timely_B=%u missing=%llu credit=%u",
            b->link_id, g->delivered, u->prior_bytes, (unsigned long long)u->order.missing, u->credit);
    }
    u->progress_us = get_time_us();
    if (g->end.rx_point.time_us) u->seen = g->end.rx_point;
    if (u->tail.ceiling_Bps && u->progress_us > u->tail.until_us) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive ceiling expired rate_Bps=%u", b->link_id, u->tail.ceiling_Bps);
        u->tail.ceiling_Bps = 0;
    }
    if (u->tail.through) observe_tail(&u->tail, g, b->link_id, u->progress_us);
    if (b->min_rtt_us == UINT32_MAX) return NULL;
    if (g->burst_Bps && u->policy == ADAPTIVE_SPEED && !p->draining && !u->stall_us) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive burst drain rate_Bps=%u->%u inflight=%u", b->link_id,
            p->safe_rate, g->burst_Bps, link->inflight_bytes);
        unsigned from = bbr_diagnostic_phase(b);
        u->next = (struct adaptive_growth){0};
        u->tail = (struct adaptive_tail){0};
        u->test_window = u->low = u->refine = 0;
        u->at_limit = 1;
        start_drain(u, link, g->burst_Bps);
        p->safe_cwnd = window(u, link, p->safe_rate);
        record(b, from, BBR_DIAG_FORWARD_QUEUE, input, p->drain_cwnd, g->burst_Bps);
        apply(u, link, seq);
        return NULL;
    }
    // До первого раунда на коротком пути уже знаем, что целый кадр успел пройти за один RTT.
    // Ограничиваем подсказку стартовым потолком и не экстраполируем интервалы короче миллисекунды.
    if (!u->feedback_us && !u->stall_us && g->end.rtt_us && !g->end.lost) {
        uint32_t rate = clamp(1000000ULL*g->end.acked_line / maximum(1000, g->end.rtt_us), 0, BBR_BOOTSTRAP_BYTES_PER_SEC);
        if (rate > p->safe_rate) {
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive initial DATA line_B=%u RTT_us=%u pace_Bps=%u->%u",
                b->link_id, g->end.acked_line, g->end.rtt_us, p->safe_rate, rate);
            p->safe_rate = rate;
        }
    }
    int shorter = !p->baseline_us || (g->min_rtt_us && g->min_rtt_us < p->baseline_us);
    if (shorter) p->baseline_us = g->min_rtt_us ? g->min_rtt_us : b->min_rtt_us;
    if (g->min_rtt_us && g->min_rtt_us < u->window_rtt_us) {
        // ACK уже вернулся быстрее. Лишнее место закрываем сразу, включая незавершённый разгон и разгрузку.
        uint32_t previous = u->window_rtt_us;
        u->window_rtt_us = g->min_rtt_us > p->baseline_us + 10000ULL ? g->min_rtt_us : 0;
        u->extra = 0;
        uint32_t target = window(u, link, p->safe_rate);
        if (target < p->safe_cwnd) {
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive shorter RTT_us=%u->%u base_us=%u window=%u->%u",
                b->link_id, previous, g->min_rtt_us, p->baseline_us, p->safe_cwnd, target);
            p->safe_cwnd = target;
            u->test_window = u->test_us = u->candidate_us = 0;
            if (p->draining) p->drain_cwnd = clamp(p->drain_cwnd, 0, window(u, link, p->drain_rate));
            else if (p->deadline_tb) p->step_cwnd = clamp(p->step_cwnd, 0, window(u, link, p->step_rate));
        }
    } else if (shorter && u->before) {
        // Для расширения здесь ещё нет замера спроса.
        p->safe_cwnd = clamp(p->safe_cwnd, 0, window(u, link, p->safe_rate));
    }
    // На длинном пути четырёх DATA может не хватить для стартового темпа. Начинать замер заново
    // стоит только при запасе на целое новое окно. Иначе подача иссякнет уже во время пробы.
    if (u->policy == ADAPTIVE_LATENCY && !u->feedback_us && !p->deadline_tb && !u->stall_us && g->min_rtt_us &&
        u->variation.count >= 2 && !u->variation.large) {
        uint32_t opened = window(u, link, p->safe_rate);
        uint64_t queued = etcp_tx_queued(link->etcp);
        uint64_t stream = link->etcp->stream_queued_bytes;
        int enough = queued >= opened || stream >= opened - queued;
        if (opened > p->safe_cwnd)
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive initial window %s RTT_us=%u pace_Bps=%u intervals=%u "
                "DATA=%u target=%u queued_B=%llu stream_B=%llu", b->link_id, enough ? "expand" : "keep for low demand",
                p->baseline_us, p->safe_rate, u->variation.count, p->safe_cwnd, opened, (unsigned long long)queued, (unsigned long long)stream);
        if (opened > p->safe_cwnd && enough) {
            p->safe_cwnd = opened;
            p->started_tb = get_time_tb();
            begin_round(u, b);
            apply(u, link, seq);
            return NULL;
        }
    }
    if (p->deadline_tb && get_time_tb() >= p->deadline_tb) {
        uint32_t cwnd, pace;
        adaptive_expire(b, &cwnd, &pace);
        apply(u, link, seq);
        return NULL;
    }
    // Только у короткой пробы по ACK_TILL нет старого долга. При разборе очереди после обрыва
    // запоздавшие точки могут снова сбросить серию. Там сохраняем проверку по свежей доставке.
    uint32_t bytes = u->till_probe ? g->recovery_bytes : g->acked;
    if (u->stall_us && !link->tx_stalled && bytes) {
        uint32_t rtt = u->till_probe ? g->recovery_rtt_us : g->max_rtt_us;
        uint32_t margin = adaptive_recovery_margin_us(u);
        if (rtt && rtt <= (uint64_t)p->baseline_us + margin)
            u->recovered_bytes += bytes;
        else u->recovered_bytes = 0;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive recovery sample RTT_us=%u baseline_us=%u margin_us=%u till_probe=%d bytes=%u clean_bytes=%u",
            b->link_id, rtt, p->baseline_us, margin, u->till_probe, bytes, u->recovered_bytes);
        // Из четырёх разрешённых DATA одна может быть повтором или коротким концом кадра.
        // Для раннего выхода по скорости той же группе нужна свежая точка RX.
        uint32_t burst = g->acked ? g->burst_Bps : 0;
        if (u->recovered_bytes >= 3*link->etcp->normalizer->frag_size || burst) {
            uint32_t prior = p->safe_rate;
            p->safe_rate = burst ? clamp(burst, 8000, prior) : release_rate(u, prior);
            if (p->safe_rate < prior) {
                p->safe_cwnd = window(u, link, p->safe_rate);
                // Дождаться отклика полного окна и замера при новом темпе до следующего разгона.
                uint64_t next = get_time_tb() + (2ULL*p->baseline_us + 99)/100;
                if (p->next_tb < next) p->next_tb = next;
            }
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive recovery by %s elapsed_us=%llu clean_bytes=%u baseline_us=%u "
                "credit=%u window=%u release_Bps=%u pace_Bps=%u->%u", b->link_id, burst ? "burst" : "RTT",
                (unsigned long long)(u->progress_us-u->stall_us),
                u->recovered_bytes, p->baseline_us, u->credit, p->safe_cwnd, u->release.peak_Bps, prior, p->safe_rate);
            u->stall_us = 0;
            // Первые DATA могли пройти по пустой очереди и на сузившемся пути. В Low Latency проверяем
            // наклон прямой задержки на первой серии, отправленной уже при открытом окне.
            steady(b);
            begin_round(u, b);
            if (u->policy == ADAPTIVE_LATENCY) u->round.weight_pm = 1000;
            apply(u, link, seq);
            return NULL;
        }
    }
    if (g->tail) return NULL;
    if (u->epoch_tb != p->started_tb || !u->round.span_us) begin_round(u, b);
    const struct adaptive_train* train = &u->round.train;
    if (train->first && p->deadline_tb) {
        if (train->count < ADAPTIVE_TRAIN_PACKETS) return NULL;
        // Скидка на погрешность меток. Замер не меняет опору, а только задаёт следующую пробу.
        uint32_t step = clamp(960ULL*train->rate / p->safe_rate, 1000, 1000*ADAPTIVE_TRAIN_GAIN) - 1000;
        int limited = train->rate && 10ULL*train->rate < 9ULL*ADAPTIVE_TRAIN_GAIN*p->safe_rate;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive train result base=%u estimate=%u step_pm=%u limited=%d",
            b->link_id, p->safe_rate, train->rate, step, limited);
        steady(b);
        u->at_limit = limited && !step;
        u->next = (struct adaptive_growth){.step_pm=step, .kind=step && limited ? GROW_VERIFY_LIMIT : GROW_NORMAL};
        record(b, BBR_DIAG_CRUISE_PROBE, step ? BBR_DIAG_PHASE_CHANGE : BBR_DIAG_NOISY, input, p->safe_cwnd, train->rate);
        begin_round(u, b);
        apply(u, link, seq);
        return NULL;
    }
    struct adaptive_measurement m;
    uint64_t previous = u->round.last.time_us;
    if (u->rise_us) {
        uint64_t now = get_time_tb();
        u->progress_ns = adaptive_progress(u, now);
        u->rise_tb = now;
    }
    int ready = adaptive_measure(&u->round, g, &m);
    // Под нагрузкой полезнее закончить замер следующей парой TX/RX. Без пар сохраняем
    // возможность принять решение по одной доставке через ещё один интервал фильтра.
    if (ready && !u->stall_us && m.busy && !m.tx_us && m.rx_us < 2ULL*u->round.span_us) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive wait for paired TX span_us=%u RX_us=%llu",
            b->link_id, u->round.span_us, (unsigned long long)m.rx_us);
        ready = 0;
    }
    if (u->model != MODEL_AUTO && u->model != MODEL_BRAKE) u->round.brake_pm = 0;
    u->peak_brake_pm = maximum(u->peak_brake_pm, u->round.brake_pm);
    if (u->rise_us)
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive delay slope tx_us=%llu rx_us=%llu brake_pm=%u progress_us=%llu",
            b->link_id, (unsigned long long)(u->round.last_us - u->round.first_us),
            (unsigned long long)(u->round.last.time_us - u->round.first.time_us), u->round.brake_pm,
            (unsigned long long)(u->progress_ns/1000));
    if (u->stall_us && !link->tx_stalled && u->round.intervals && u->round.last.time_us > previous &&
        g->max_rtt_us && g->max_rtt_us <= 4ULL*b->min_rtt_us)
        u->credit = clamp((uint64_t)u->credit + g->acked, 0, link->etcp->max_inflight);
    const char* action = NULL;
    if (ready) {
        u->gap_us = clamp(m.rx_us/u->round.intervals, 1, 1000000);
        u->feedback_us = maximum(g->feedback_us, p->baseline_us);
        // Удержание не входит в базовый RTT. Не переносим долгую паузу обработки у пира в размер окна.
        u->hold_us = clamp(u->round.hold_us, 0, p->baseline_us/6);
        // Поздние DATA медленной ветви не всегда продвигают точку RX. Оценка RTT видит и эти ACK.
        u->jitter_us = link->data_jitter_valid ? link->data_jitter_us : 0;
        *out = (struct adaptive_decision){.round=u->round, .sample=m, .started_tb=p->started_tb, .deadline_tb=p->deadline_tb,
            .base=p->safe_rate, .requested=p->step_rate, .prior_tx=u->prior_tx, .prior_rx=u->before,
            .phase=bbr_diagnostic_phase(b), .at_limit=u->at_limit};
        action = decide(u, link, out, input);
        if (out->phase == BBR_DIAG_CRUISE_PROBE && (!p->deadline_tb || p->draining) && u->at_limit &&
            u->model == MODEL_AUTO && out->round.response_us && m.busy && g->tx.serial && g->tx.serial < link->tx_link_serial) {
            // Слабая новая выборка не отменяет предыдущую оценку и не продлевает срок её действия.
            u->tail.through = link->tx_link_serial;
            u->tail.confirmed = 0;
            u->tail.sample = (struct adaptive_measurement){0};
            u->tail.round = (struct adaptive_round){.weight_pm=1000, .noise_us=out->round.noise_us,
                .hypothesis_Bps=p->safe_rate, .span_us=15000, .queue_us=UINT32_MAX, .min_rtt_us=UINT32_MAX};
            adaptive_measure(&u->tail.round, g, &u->tail.sample);
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive tail start first=%llu through=%llu base_Bps=%u", b->link_id,
                (unsigned long long)g->tx.serial, (unsigned long long)u->tail.through, p->safe_rate);
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive decision=%s safe_Bps=%u->%u limit=%d->%d paired=%llu forecast=%d",
            b->link_id, action, out->base, p->safe_rate, out->at_limit, u->at_limit, (unsigned long long)m.paired_bytes, out->forecast);
    }
    apply(u, link, seq);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive group count=%u delivered=%u loaded=%u/%u feedback_us=%u pace=%u cwnd=%u intervals=%u",
        b->link_id, g->count, g->delivered, g->loaded, g->acked, g->feedback_us, link->bbr_model_pacing, link->bbr_model_cwnd, u->round.intervals);
    return action;
}
