/* Измерения регулятора UDP. Время RX общее для записей ACK, нагрузка и RTT индивидуальны. */
#include <math.h>

#include "etcp_adaptive.h"
#include "../lib/debug_config.h"

void adaptive_wait_update(struct adaptive_wait* w, enum adaptive_block next, uint64_t now) {
    if (w->reason && now >= w->since_us) {
        uint64_t dt = now - w->since_us;
        if (w->reason == WAIT_WINDOW && w->pace_due_us > w->since_us) {
            uint64_t paced = w->pace_due_us > now ? dt : w->pace_due_us - w->since_us;
            w->elapsed[WAIT_PACER] += paced;
            dt -= paced;
        }
        w->elapsed[w->reason] += dt;
    }
    w->since_us = now;
    w->reason = next;
}

unsigned adaptive_gain(const struct adaptive_measurement* m, uint32_t base, uint32_t requested,
                       uint32_t prior_tx, uint32_t prior_rx, uint32_t error) {
    if (!m->busy) return BBR_DIAG_NO_DATA;
    if (!prior_tx || !prior_rx) return BBR_DIAG_NOISY;
    uint32_t achieved = m->tx < requested ? m->tx : requested;
    if (achieved <= base || achieved <= prior_tx)
        return m->tx_us && m->window_us > m->tx_us/10 ? BBR_DIAG_WINDOW_LIMIT : BBR_DIAG_NO_TX_GAIN;
    if (m->rx <= prior_rx) return BBR_DIAG_FLAT_BW;
    uint32_t gain = m->rx - prior_rx;
    if (gain <= error) return BBR_DIAG_NOISY;
    return 2ULL*gain >= achieved-prior_tx ? BBR_DIAG_PROBE_ACCEPTED : BBR_DIAG_FLAT_BW;
}

// Вычитаем из оборота базовый RTT и измеренный рост прямой очереди. Остаток — лишь признак нагрузки
// на обратном пути. При частых коротких обгонах оставляем больше времени на передачу группы
// и повторного списка. При сильном или неизвестном разбросе сохраняем короткое ожидание.
void adaptive_ack_budget(struct adaptive_feedback* f, struct ETCP_LINK* link, uint64_t now) {
    const struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    uint64_t echo = link->timestamp_rtt_us;
    uint32_t hold = link->ack_hold_us;
    uint32_t rtt = link->rtt_last * 100u;
    uint64_t base = (uint64_t)rx->ref_us + rx->delay_us;
    uint32_t excess = rtt > base ? (uint32_t)(rtt-base) : 0;
    int reorder = link->rx_order.reordered >= ETCP_LINK_REORDER_LIMIT;
    uint32_t limit = adaptive_ack_limit(rx->ref_us, reorder);
    // При обгонах включаем длинные группы на плотном потоке. Небольшой спад частоты DATA
    // не должен снова перегрузить обратный путь. Для редких кадров сохраняем частые ACK.
    const struct ETCP_DATA_HISTORY* h = link->data_history;
    unsigned intervals = hold ? 2 : 3;
    int groupable = !reorder || (etcp_rx_low_jitter(link, now) && h->profile_span_us &&
        (h->profile_samples - 1ULL) * limit >= (uint64_t)intervals * h->profile_span_us);
    if (!echo || now < echo || now-echo > BBR_RX_HISTORY_US || now < rx->ref_at_us || now-rx->ref_at_us > 3000000 ||
        !limit || !groupable) {
        *f = (struct adaptive_feedback){0};
        hold = 0;
    } else if (echo != f->echo_us) {
        if (echo < f->echo_us || echo-f->echo_us > BBR_RX_HISTORY_US) {
            f->high_us = f->low_us = 0;
            hold = 0;
        }
        f->echo_us = echo;
        if (excess > rx->ref_us/10 + 2ULL*rx->jitter_us + ETCP_ACK_DELAY_US) {
            if (!f->high_us) f->high_us = echo;
        } else f->high_us = 0;
        if (excess <= ETCP_ACK_DELAY_US) {
            if (!f->low_us) f->low_us = echo;
        } else f->low_us = 0;
        // У группы ещё есть время передачи на обратном пути. Оставляем ему часть 20% запаса RTO.
        if (f->high_us && echo-f->high_us >= rx->ref_us/2) {
            hold = limit;
            f->high_us = 0;
        }
        // Свободная очередь может быть следствием самой группировки. Возвращаемся к частым ACK
        // постепенно, давая обратной связи целый оборот на проверку каждого уменьшения.
        if (hold && f->low_us && echo-f->low_us >= rx->ref_us) {
            hold = hold * 3 / 4;
            if (hold <= ETCP_ACK_DELAY_US) hold = 0;
            f->low_us = 0;
        }
    }
    if (hold > limit) hold = limit;
    if (link->ack_hold_us == hold) return;
    link->ack_hold_us = hold;
    link->ack_group = hold ? 32 : 0;
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive ACK group=%u hold_us=%u echo_us=%u reference_us=%u "
        "forward_us=%u excess_us=%u noise_us=%u reordered=%u limit_us=%u samples=%u span_us=%u required_intervals=%u groupable=%u",
        link->local_link_id, link->ack_group, hold ? hold : ETCP_ACK_DELAY_US, rtt, rx->ref_us, rx->delay_us,
        excess, rx->jitter_us, link->rx_order.reordered, limit, h ? h->profile_samples : 0, h ? h->profile_span_us : 0,
        reorder ? intervals : 0, groupable);
}

void adaptive_confirm(struct adaptive_group* g, struct adaptive_path* u, uint64_t id, uint64_t epoch_serial) {
    struct adaptive_original* a = &u->history[(id >> 16) % ADAPTIVE_TX_HISTORY];
    if (!id || id != a->id || a->tx.serial >> 32 != epoch_serial >> 32) return;
    if (a->tx.serial > g->highest) g->highest = a->tx.serial;
    if (a->tx.serial == u->order.missing) g->closed = 1;
    a->id = 0;
}

// Достаточно следить за первым номером, который удерживает непрерывную доставку.
// Более поздние дыры увидим после продвижения ACK_TILL. Срок обычного повтора остаётся верхней границей.
uint64_t adaptive_order_due(struct adaptive_path* u, const struct adaptive_group* g, const struct ETCP_LINK* link, uint64_t now) {
    struct adaptive_order* o = &u->order;
    if (o->highest >> 32 != link->tx_link_serial >> 32) *o = (struct adaptive_order){0};
    if (g->highest > o->highest) o->highest = g->highest;
    if (!u->stall_us && o->peak_us && now - o->peak_us > BBR_RX_HISTORY_US) {
        o->peak_us = 0;
        o->reorder_us = 0;
    }
    if (g->closed && o->missing && !u->stall_us) {
        uint64_t elapsed = now - o->since_us;
        if (elapsed <= BBR_RX_HISTORY_US && elapsed >= o->reorder_us) {
            o->reorder_us = (uint32_t)elapsed;
            o->peak_us = now;
        }
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] ACK reorder serial=%llu elapsed_us=%llu peak_us=%u",
            link->local_link_id, (unsigned long long)o->missing, (unsigned long long)elapsed, o->reorder_us);
    }
    uint32_t next = link->etcp->rx_ack_till + 1;
    const struct adaptive_original* a = &u->history[next % ADAPTIVE_TX_HISTORY];
    if (!a->id || a->id >> 16 != next || a->tx.serial >> 32 != o->highest >> 32 || a->tx.serial >= o->highest) {
        o->missing = 0;
        return 0;
    }
    if (o->missing != a->tx.serial) {
        o->missing = a->tx.serial;
        o->since_us = now;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] ACK overtook seq=%u serial=%llu highest=%llu",
            link->local_link_id, next, (unsigned long long)o->missing, (unsigned long long)o->highest);
    }
    // Учитываем и задержку обратной связи. Даже на ровном канале даём собраться следующей группе ACK.
    uint64_t grace = 2ULL * u->jitter_us;
    if (grace < o->reorder_us) grace = o->reorder_us;
    return o->since_us + grace + (u->hold_us > ETCP_ACK_DELAY_US ? u->hold_us : ETCP_ACK_DELAY_US);
}

// Оцениваем шум и по поздним попыткам. Исключаем повторное чтение последней метки при неполном ACK.
static void variation_add(struct adaptive_variation* v, const struct ETCP_ACK_TIMING* t) {
    if (!t->attempt_id || t->attempt_id == v->attempt || !t->local_ack_us || t->local_ack_us < v->ack_us) return;
    if (v->ack_us && t->local_ack_us-v->ack_us <= BBR_RX_HISTORY_US) {
        int64_t delay = t->forward_clock_us;
        uint64_t diff = delay > v->delay_us ? (uint64_t)delay-v->delay_us : (uint64_t)v->delay_us-delay;
        // Изменение на 0,4 мс заметно на коротком замере. Более 4 мс превышает допуск точной пробы.
        unsigned level = (diff > 400) + (diff > 4000);
        unsigned old = v->history[v->cursor];
        v->history[v->cursor] = level;
        v->cursor = (v->cursor + 1) % sizeof(v->history);
        if (v->count < sizeof(v->history)) v->count++;
        v->changes += (level > 0) - (old > 0);
        v->large += (level > 1) - (old > 1);
    } else *v = (struct adaptive_variation){0};
    v->ack_us = t->local_ack_us;
    v->attempt = t->attempt_id;
    v->delay_us = t->forward_clock_us;
}

// Ограничение уже применяется к максимальной скорости шейпера. Счётчик пира не должен переполнить произведение.
static uint32_t rate(uint64_t bytes, uint64_t us) {
    if (bytes > UINT64_MAX / 1000000) return UINT32_MAX;
    uint64_t value = bytes * 1000000 / us;
    return value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
}

// У записей одной датаграммы общий счётчик RX, но индивидуальные времена приёма DATA.
// Считаем скорости по разным границам. Между TX оплачен первый кадр, между RX пришёл последний.
static void train_collect(struct adaptive_train* train, const struct ETCP_ACK_TIMING* t, uint64_t serial, uint32_t line_bytes) {
    if (serial < train->first || train->count >= ADAPTIVE_TRAIN_PACKETS) return;
    if (serial != train->first + train->count || !line_bytes || t->local_send_us < train->tx_us || t->peer_receive_us <= train->last_rx_us) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "Adaptive discard train first=%llu serial=%llu count=%u bytes=%u RX_us=%llu previous=%llu",
            (unsigned long long)train->first, (unsigned long long)serial, train->count, line_bytes,
            (unsigned long long)t->peer_receive_us, (unsigned long long)train->last_rx_us);
        train->rate = 0;
        train->count = ADAPTIVE_TRAIN_PACKETS;
        return;
    }
    train->last_rx_us = t->peer_receive_us;
    if (!train->count) {
        train->tx_us = t->local_send_us;
        train->rx_us = t->peer_receive_us;
        train->first_bytes = line_bytes;
    } else train->bytes += line_bytes;
    if (++train->count != ADAPTIVE_TRAIN_PACKETS) return;
    uint64_t tx = t->local_send_us - train->tx_us, rx = t->peer_receive_us - train->rx_us;
    uint32_t sent = tx ? rate(train->bytes - line_bytes + train->first_bytes, tx) : 0;
    uint32_t received = rate(train->bytes, rx);
    if (sent < train->rate) train->rate = sent;
    if (received < train->rate) train->rate = received;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "Adaptive train packets=%u TX_us=%llu RX_us=%llu TX_Bps=%u RX_Bps=%u estimate_Bps=%u",
        train->count, (unsigned long long)tx, (unsigned long long)rx, sent, received, train->rate);
}

// На выходе из паузы интервалы между ACK искажены. Сравниваем интервалы DATA на двух концах.
// Берём самый быстрый отрезок, чтобы разрыв между кадрами видео не стал оценкой полосы.
static void measure_release(struct adaptive_release* r, const struct bbr_rate_sample* s, const struct ETCP_LINK* link) {
    const struct bbr_rx_point* rx = &s->rx_point;
    // В ACK группы общий счётчик RX. У ранних DATA он уже включает более поздние отправки.
    if (rx->time_us > link->ack_timing.peer_receive_us) return;
    if (r->time_us) {
        if (rx->time_us <= r->time_us || rx->bytes <= r->bytes || link->ack_timing.local_send_us < r->sent_us) return;
        uint64_t bytes = rx->bytes - r->bytes, us = rx->time_us - r->time_us;
        if (bytes < 3ULL*link->etcp->normalizer->frag_size) return;
        // Пауза между кадрами не проверяет прежнюю полосу. Допуск шейпера покрывает накопленный кредит и долг.
        uint64_t sent = link->ack_timing.local_send_us - r->sent_us;
        uint32_t tx = sent <= s->pacer_slack_us ? UINT32_MAX : rate(bytes, sent - s->pacer_slack_us);
        // Как в burst_rate, доставка должна отстать от подачи минимум на четверть интервала.
        uint64_t rise = s->rel_tt_us > r->rel_tt_us ? (uint64_t)s->rel_tt_us - r->rel_tt_us : 0;
        uint32_t speed = tx >= link->bbr->udp.safe_rate && us <= s->forward.delay_us && rise > us/4 ? rate(bytes, us) : 0;
        if (speed > r->peak_Bps) r->peak_Bps = speed;
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive release bytes=%llu TX_us=%llu RX_us=%llu rise_us=%llu "
            "forward_us=%u base_Bps=%u rate_Bps=%u peak_Bps=%u", link->local_link_id, (unsigned long long)bytes,
            (unsigned long long)sent, (unsigned long long)us, (unsigned long long)rise, s->forward.delay_us,
            link->bbr->udp.safe_rate, speed, r->peak_Bps);
    }
    r->time_us = rx->time_us;
    r->sent_us = link->ack_timing.local_send_us;
    r->rel_tt_us = s->rel_tt_us;
    r->bytes = rx->bytes;
}

// Два соседних интервала приёма должны дать одну скорость с учётом разной длины пакетов.
// Время на каждом конце считаем на своих часах. Запоздалый ACK прерывает серию.
static uint32_t burst_rate(struct adaptive_spacing* r, uint64_t sent, uint64_t received, uint64_t bytes,
                           const struct adaptive_tx* original, const struct bbr_udp_probe* p) {
    if (received <= r->rx_us) {
        r->pair_Bps = 0;
        return 0;
    }
    uint64_t rx = received - r->rx_us;
    uint64_t tx = sent > r->tx_us ? sent - r->tx_us : r->tx_us - sent;
    // Соседи у получателя могли отправиться через несколько DATA и даже в обратном порядке.
    // Время TX соответствует байтам между началами двух отправок, RX — размеру пришедшей DATA.
    uint64_t sent_bytes = bytes;
    if (original) {
        uint64_t begin = original->paid - original->line_bytes;
        sent_bytes = begin > r->bytes ? begin - r->bytes : r->bytes - begin;
        r->bytes = begin;
    }
    uint32_t previous = r->pair_Bps;
    r->pair_Bps = 0;
    if (rx > p->baseline_us/2) r->peak_Bps = 0;
    // Отсекаем короткие интервалы с большой относительной погрешностью и паузы между окнами.
    // Доставка должна отстать минимум на четверть и от подачи, и от прежнего темпа.
    if (r->rx_us && rx >= 500 && rx <= p->baseline_us/2) {
        uint32_t speed = rate(bytes, rx);
        if (original && speed > r->peak_Bps) r->peak_Bps = speed;
        int slower = tx < rx - rx/4;
        if (sent_bytes != bytes) slower = sent_bytes && (!tx || 4ULL*speed < 3ULL*rate(sent_bytes, tx));
        if (slower && 4ULL*speed < 3ULL*p->safe_rate) r->pair_Bps = speed;
    }
    r->tx_us = sent;
    r->rx_us = received;
    uint32_t fast = previous > r->pair_Bps ? previous : r->pair_Bps;
    uint32_t slow = previous < r->pair_Bps ? previous : r->pair_Bps;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "Adaptive burst TX_us=%llu RX_us=%llu TX_B=%llu RX_B=%llu rates_Bps=%u/%u",
        (unsigned long long)tx, (unsigned long long)rx, (unsigned long long)sent_bytes, (unsigned long long)bytes, previous, r->pair_Bps);
    // На короткой серии принимаем только близкие оценки (разброс до 3%). Выбираем большую.
    return fast - slow <= fast/32 ? fast : 0;
}

void adaptive_collect(struct adaptive_group* g, struct adaptive_path* u, const struct ETCP_LINK* link,
                      const struct bbr_rate_sample* s, int limited) {
    const struct bbr_udp_probe* p = &link->bbr->udp;
    const struct ETCP_ACK_TIMING* t = &link->ack_timing;
    uint64_t serial = link->forward_feedback_serial;
    g->count++;
    if (u->model == MODEL_AUTO && !u->stall_us) variation_add(&u->variation, t);
    g->delivered += s->acked_bytes;
    // В короткой пробе Low Latency все DATA могут подтвердиться одним ACK. Их метки приёма индивидуальны.
    const struct adaptive_original* a = &u->history[(t->attempt_id >> 16) % ADAPTIVE_TX_HISTORY];
    if (u->stall_us && u->policy == ADAPTIVE_LATENCY && !u->release.peak_Bps &&
        t->local_send_us >= u->stall_us && s->rtt_us && s->rtt_us != UINT32_MAX && t->attempt_id && s->acked_line && a->id == t->attempt_id) {
        uint32_t burst = burst_rate(&u->spacing, t->local_send_us, t->peer_receive_us, s->acked_line, &a->tx, p);
        // Поздние записи того же ACK могут опровергнуть случайное совпадение двух медленных интервалов.
        if (burst > g->burst_Bps) g->burst_Bps = burst;
        if (g->burst_Bps && 4ULL*g->burst_Bps < 3ULL*u->spacing.peak_Bps) {
            DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "Adaptive recovery discard burst=%u peak=%u", g->burst_Bps, u->spacing.peak_Bps);
            g->burst_Bps = 0;
        }
    }
    if (u->round.train.first && p->deadline_tb && s->rx_point.time_us)
        train_collect(&u->round.train, t, serial, s->acked_line);
    // У повтора и запоздавшего ACK нет свежей rx_point. В ETCP их полёт уже освобождён.
    if (s->rx_point.time_us <= u->seen.time_us || s->rx_point.bytes <= u->seen.bytes) return;
    // У истёкшей пробы ещё могут приходить свежие замеры прямой очереди. Между двумя отчётами ACK
    // берём все байты на сокете, включая пропущенные записи. Одна точка RX на всю группу.
    const struct bbr_rx_point* x = &s->rx_point;
    if (u->policy == ADAPTIVE_SPEED && !u->stall_us && !p->draining && !g->burst_Bps &&
        x->time_us > u->spacing.rx_us && x->bytes > u->spacing.bytes) {
        int loaded = !s->is_app_limited && (s->data_pending || limited);
        if (!loaded || !(s->forward.marks & BBR_FWD_VALID) || s->forward.delay_us <= ADAPTIVE_SPEED_QUEUE_US + (uint64_t)u->jitter_us) {
            u->spacing = (struct adaptive_spacing){0};
        } else {
            uint64_t bytes = x->bytes - u->spacing.bytes;
            u->spacing.bytes = x->bytes;
            uint32_t burst = burst_rate(&u->spacing, t->local_send_us, x->time_us, bytes, NULL, p);
            if (burst && 3ULL*burst < p->safe_rate && p->safe_rate > 8000) g->burst_Bps = burst;
        }
    }
    if (adaptive_waiting(u, link) && u->policy == ADAPTIVE_LATENCY && t->local_send_us < u->stall_us) {
        uint32_t margin = adaptive_recovery_margin_us(u);
        if (s->rtt_us && s->rtt_us <= (uint64_t)p->baseline_us + margin && s->data_to_ack_us && s->data_to_ack_us <= u->stall_rto_us)
            g->timely += s->acked_bytes;
        // Один лишь высокий RTT бывает и при задержке ACK. Нужен замер очереди со стороны получателя.
        if (p->baseline_us && s->rtt_us != UINT32_MAX && s->rtt_us > (uint64_t)p->baseline_us + margin &&
            (s->forward.marks & BBR_FWD_VALID) && s->forward.delay_us > margin)
            measure_release(&u->release, s, link);
    }
    int tail = u->tail.through && serial <= u->tail.through;
    if (!tail && (s->forward_sent_tb < p->started_tb || (u->stall_us && t->local_send_us < u->stall_us) ||
        (p->deadline_tb && !p->draining && serial < u->first_serial))) return;
    // При неполной подаче измеряем уже отправленные подряд DATA, без пауз между кадрами.
    if (u->policy == ADAPTIVE_LATENCY && !p->deadline_tb && !u->stall_us && !u->at_limit && p->safe_rate && s->acked_line) {
        struct adaptive_train* train = &u->round.train;
        // Начинаем заново после пропуска или паузы длиннее полутора расчётных интервалов серии.
        if (!train->count || serial != train->first + train->count || t->local_send_us < train->tx_us ||
            t->local_send_us - train->tx_us > 1500000ULL * (train->first_bytes + (uint64_t)train->bytes) / p->safe_rate)
            *train = (struct adaptive_train){.first=serial, .rate=UINT32_MAX};
        train_collect(train, t, serial, s->acked_line);
        if (train->count == ADAPTIVE_TRAIN_PACKETS) {
            if (train->rate > u->round.peak_Bps) u->round.peak_Bps = train->rate;
            *train = (struct adaptive_train){0};
        }
    }
    // Учитываем подачу до последней свежей DATA группы. Время RX берётся на сокете, peer_receive_us — после crypto.
    // Если сокет прочитал ещё что-то ПОСЛЕ обработки этой DATA, граница RX заведомо ушла вперёд (например, parity).
    g->end = *s;
    g->sent_us = t->local_send_us;
    if (a->id && a->id == t->attempt_id && a->tx.serial == serial && s->rx_point.time_us <= t->peer_receive_us) g->tx = a->tx;
    else g->tx = (struct adaptive_tx){0};
    // При общей точке RX выбираем последнюю DATA. В смешанной группе новые ACK заменят старую
    // границу, а статистика текущего раунда будет содержать только DATA после торможения.
    g->tail = tail;
    if (tail) return;
    g->acked += s->acked_bytes;
    if (!s->is_app_limited && (s->data_pending || limited)) g->loaded += s->acked_bytes;
    g->limited += !!limited;
    if (s->rtt_us && s->rtt_us != UINT32_MAX) {
        if (!g->min_rtt_us || s->rtt_us < g->min_rtt_us) g->min_rtt_us = s->rtt_us;
        if (s->rtt_us > g->max_rtt_us) g->max_rtt_us = s->rtt_us;
    }
    if (s->data_to_ack_us > g->feedback_us) g->feedback_us = s->data_to_ack_us;
    if (s->rtt_us && s->data_to_ack_us > s->rtt_us && s->data_to_ack_us - s->rtt_us > g->hold_us)
        g->hold_us = s->data_to_ack_us - s->rtt_us;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive ACK serial=%llu TX_us=%llu peer_us=%llu RX=%llu/%llu paired=%d load=%u/%u",
        link->local_link_id, (unsigned long long)serial, (unsigned long long)g->sent_us, (unsigned long long)t->peer_receive_us,
        (unsigned long long)s->rx_point.bytes, (unsigned long long)s->rx_point.time_us, !!g->tx.serial, g->loaded, g->acked);
}

// Между двумя метками TX шейпер оплатил левый кадр, между RX пришёл правый. Для оценки
// роста очереди относим обе границы к концу кадра. Поправка равна нулю для равных размеров.
static uint64_t paired_interval(const struct adaptive_round* r, const struct adaptive_group* g) {
    uint64_t raw = g->sent_us - r->first_us;
    if (!r->hypothesis_Bps || r->tx_begin.line_bytes == g->tx.line_bytes) return raw;
    int64_t delta = ((int64_t)g->tx.line_bytes - r->tx_begin.line_bytes)*1000000 / r->hypothesis_Bps;
    return delta < 0 && raw <= (uint64_t)-delta ? 0 : raw + delta;
}

// Одна прямая по свежим границам TX. Дисперсию оцениваем после вычитания наклона, чтобы рост очереди не увеличивал допуск.
static void delay_fit_add(struct adaptive_round* r, int64_t delay_us) {
    struct adaptive_delay_fit* f = &r->fit;
    if (!f->count) f->origin_us = delay_us;
    double x = r->last_us-r->first_us, y = (double)delay_us-f->origin_us;
    double dx = x-f->x, dy = y-f->y;
    f->count++;
    f->x += dx/f->count;
    f->y += dy/f->count;
    f->xx += dx*(x-f->x);
    f->xy += dx*(y-f->y);
    f->yy += dy*(y-f->y);
    r->brake_pm = 0;
    if (f->count < 3 || f->xx < 1 || x < 2000) return;
    double slope = f->xy/f->xx;
    double variance = fmax(100.0*100.0, (f->yy-slope*f->xy)/(f->count-2));
    // Не больше одной независимой точки за 4 мс. Это запас на корреляцию ACK из одной пачки.
    double independent = fmin(f->count, 1+x/4000);
    double margin = 3*sqrt(variance*f->count/(independent*f->xx))*x;
    if (f->count < 6) margin = fmax(margin, r->noise_us);
    double w = r->weight_pm/1000.0;
    f->sigma_us = fmin(sqrt(variance), UINT32_MAX);
    f->margin_us = (1-w)*r->noise_us + w*fmin(8000, fmax(300, margin));
    f->rise_us = fmin(UINT32_MAX, fmax(0, (1-w)*y+w*slope*x));
    uint64_t tx = r->last_us-r->first_us;
    if (f->rise_us > f->margin_us)
        r->brake_pm = adaptive_brake(tx+f->margin_us, tx+f->rise_us, r->response_us, f->margin_us);
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "Adaptive delay points=%u span_us=%llu weight_pm=%u sigma_us=%u margin_us=%u rise_us=%u brake_pm=%u",
        f->count, (unsigned long long)tx, r->weight_pm, f->sigma_us, f->margin_us, f->rise_us, r->brake_pm);
}

int adaptive_measure(struct adaptive_round* r, const struct adaptive_group* g, struct adaptive_measurement* m) {
    const struct bbr_rx_point* end = &g->end.rx_point;
    if (end->time_us <= r->last.time_us || end->bytes <= r->last.bytes || g->sent_us < r->last_us) return 0;
    // У первой точки RX может не быть парного TX из-за parity или перестановки DATA.
    // При появлении первой пары начинаем от неё. Если пар нет, RX остаётся доступен в обычный срок.
    int paired = !r->tx_begin.serial && g->tx.serial;
    if (r->last.time_us && (paired || end->time_us - r->last.time_us > BBR_RX_HISTORY_US)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "Adaptive restart measurement reason=%s gap_us=%llu intervals=%u",
            paired ? "first paired TX" : "idle", (unsigned long long)(end->time_us - r->last.time_us), r->intervals);
        *r = (struct adaptive_round){.queue_us=UINT32_MAX, .min_rtt_us=UINT32_MAX, .span_us=r->span_us,
                                     .quick=r->quick, .startup=r->startup, .need_tx=r->need_tx, .verify_limit=r->verify_limit,
                                     .target_us=r->target_us, .response_us=r->response_us, .noise_us=r->noise_us,
                                     .hypothesis_Bps=r->hypothesis_Bps, .weight_pm=r->weight_pm};
    }
    // Поздняя DATA другой ветви или parity внутри раунда безвредны. Границу пробы ждём до её штатного срока.
    if (r->need_tx && !r->first.time_us && !g->tx.serial) return 0;
    if (!r->first.time_us) {
        r->first = *end;
        r->first_us = g->sent_us;
        r->tx_begin = g->tx;
        r->predicted_end_us = g->sent_us;
        r->predicted_bytes = g->tx.paid - g->tx.line_bytes;
    } else {
        r->intervals++;
        if (r->hypothesis_Bps && g->tx.serial && g->tx.paid - g->tx.line_bytes > r->predicted_bytes) {
            // Отдельно обслуживаем каждый участок подачи. Если сначала линия простаивала, время до разгона
            // не компенсирует очередь более позднего участка. Источник байтов — локальная история отправок.
            uint64_t bytes = g->tx.paid - g->tx.line_bytes - r->predicted_bytes;
            r->predicted_end_us += bytes*1000000 / r->hypothesis_Bps;
            if (r->predicted_end_us < g->sent_us) r->predicted_end_us = g->sent_us;
            r->predicted_bytes = g->tx.paid - g->tx.line_bytes;
        }
    }
    r->last = *end;
    r->last_us = g->sent_us;
    r->acked += g->acked;
    r->loaded += g->loaded;
    r->limited += g->limited;
    if (g->min_rtt_us && g->min_rtt_us < r->min_rtt_us) r->min_rtt_us = g->min_rtt_us;
    if (g->max_rtt_us > r->max_rtt_us) r->max_rtt_us = g->max_rtt_us;
    if (g->hold_us > r->hold_us) r->hold_us = g->hold_us;
    if ((g->end.forward.marks & BBR_FWD_VALID) && g->end.forward.delay_us < r->queue_us) r->queue_us = g->end.forward.delay_us;
    uint64_t dt = end->time_us - r->first.time_us;
    // Учитываем только одну общую границу группы ACK. Обратная очередь не входит в ΔRX.
    if (r->weight_pm) delay_fit_add(r, g->end.rel_tt_us);
    else if (r->response_us && r->tx_begin.serial && g->tx.serial > r->tx_begin.serial && g->tx.paid > r->tx_begin.paid &&
        g->tx.paid - r->tx_begin.paid == end->bytes - r->first.bytes)
        r->brake_pm = adaptive_brake(paired_interval(r, g), dt, r->response_us, r->noise_us);
    if (r->target_us && r->first_us < r->target_us) {
        if (g->sent_us >= r->target_us && g->tx.serial) {
            // На самой вершине начинаем замер заново. Разгон не должен занижать оценку достигнутой скорости.
            r->first_us = r->last_us;
            r->first = *end;
            r->tx_begin = g->tx;
            r->predicted_end_us = g->sent_us;
            r->predicted_bytes = g->tx.paid - g->tx.line_bytes;
            r->intervals = 0;
            if (r->weight_pm) {
                r->fit = (struct adaptive_delay_fit){0};
                delay_fit_add(r, g->end.rel_tt_us);
            }
            r->acked = g->acked;
            r->loaded = g->loaded;
            r->limited = g->limited;
        }
        return 0;
    }
    if (r->intervals < 4 || dt < r->span_us) {
        // Три отдельные соседние DATA. На старте важно сразу заметить и сильное растяжение на узком пути.
        if (!r->quick || r->intervals < 2 || dt < (r->response_us ? r->span_us : 15000) || r->min_rtt_us == UINT32_MAX || !r->tx_begin.serial ||
            g->tx.serial <= r->tx_begin.serial || g->tx.serial - r->tx_begin.serial != r->intervals) return 0;
        uint64_t tx = paired_interval(r, g);
        if (!r->startup && (r->max_rtt_us - r->min_rtt_us > 1000 || tx + 1000 < dt || dt + 1000 < tx ||
            g->tx.paid <= r->tx_begin.paid || g->tx.paid - r->tx_begin.paid != end->bytes - r->first.bytes)) return 0;
    }
    *m = (struct adaptive_measurement){.rx_us=dt, .rx=rate(end->bytes-r->first.bytes, dt), .busy=r->loaded*2 >= r->acked};
    if (!m->rx) m->rx = 1;
    if (r->tx_begin.serial && g->tx.serial > r->tx_begin.serial && g->tx.paid > r->tx_begin.paid && r->last_us > r->first_us) {
        m->tx_us = paired_interval(r, g);
        uint64_t bytes = g->tx.paid-r->tx_begin.paid;
        uint64_t sent = bytes + r->tx_begin.line_bytes - g->tx.line_bytes;
        m->tx = rate(sent, r->last_us - r->first_us);
        if (bytes == end->bytes-r->first.bytes) {
            m->paired_bytes = bytes;
            m->paired_tx = rate(bytes, r->last_us - r->first_us);
        }
        if (m->paired_bytes && r->hypothesis_Bps && r->predicted_end_us >= g->sent_us) {
            m->predicted = 1;
            m->predicted_us = r->predicted_end_us - g->sent_us;
        }
        m->window_us = g->tx.window_us - r->tx_begin.window_us;
    }
    if (r->need_tx && !m->tx_us) return 0;
    return 1;
}
