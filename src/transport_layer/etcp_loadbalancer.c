// Выбор линка по индивидуальному окну DATA и pacing; ACK не занимает окно DATA.

#include "etcp_link_io.h"
#include "etcp_loadbalancer.h"
#include "etcp_adaptive.h"
#include "etcp_profile.h"
#include "../lib/debug_config.h"
#include "../lib/u_async.h"
#include <stdlib.h>
#include <stdint.h>  // For UINT64_MAX
#include <time.h>    // For timespec
#include "../lib/mem.h"

// Enable comprehensive debug output for loadbalancer module
#define DEBUG_CATEGORY_LOADBALANCER 1

// Forward declarations
static void shaper_timer_cb(void* arg);  // Shaper wait callback

// Ждём первого TB, в котором долг строго меньше разрешённого допуска, а не его полного погашения.
static void shaper_arm(struct ETCP_LINK* link) {
    if (link->shaper_timer || !link->bbr_pacing_rate) return;
    uint64_t due = etcp_pacing_due_us(link), now = get_time_us();
    if (due <= now) return;
    link->shaper_timer = uasync_set_timeout_at_us(link->etcp->instance->ua, due, link, shaper_timer_cb, "etcp_shaper");
    if (!link->shaper_timer) {
        struct ETCP_CONN* conn = link->etcp;
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] cannot schedule pacing link=%u rate_Bps=%u due_us=%llu now_us=%llu",
            conn->log_name, link->local_link_id, link->bbr_pacing_rate, (unsigned long long)due, (unsigned long long)now);
        conn->callbacks_running++; etcp_connection_close(conn); conn->callbacks_running--;
    } else {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] pacing arm link=%u rate_Bps=%u timer=%p due_us=%llu now_us=%llu fraction=%llu",
            link->etcp->log_name, link->local_link_id, link->bbr_pacing_rate, link->shaper_timer,
            (unsigned long long)due, (unsigned long long)now, (unsigned long long)link->shaper_sub_nanotime);
    }
}

void etcp_loadbalancer_set_pacing_rate(struct ETCP_LINK* link, uint32_t rate) {
    if (!link || !link->etcp) { DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "pacing: invalid link=%p", (void*)link); return; }
    uint32_t old_rate = link->bbr_pacing_rate;
    if (rate == old_rate) return;
    uint64_t now = get_time_tb(), debt = 0, credit = 0, fraction = 0;
    int was_blocked = link->shaper_timer != NULL;
    if (old_rate && rate && link->shaper_load_time_tb < now) {
        credit = now - link->shaper_load_time_tb;
        if (credit > SHAPER_BURST_DELAY_TB) credit = SHAPER_BURST_DELAY_TB;
        else fraction = link->shaper_sub_nanotime;
    } else if (old_rate && rate) {
        debt = (link->shaper_load_time_tb - now) * SUB_MODULO + link->shaper_sub_nanotime;
        // debt*old_rate/rate без переполнения: остаток и обе ставки не шире uint32.
        uint64_t quotient = debt / rate, product = (debt % rate) * old_rate;
        uint64_t tail = product / rate + !!(product % rate);
        if (quotient > (UINT64_MAX - tail) / old_rate) debt = UINT64_MAX;
        else debt = quotient * old_rate + tail;
    }
    if (link->shaper_timer) {
        uasync_cancel_timeout(link->etcp->instance->ua, link->shaper_timer); link->shaper_timer = NULL;
    }
    link->bbr_pacing_rate = rate;
    link->bandwidth = (uint32_t)(((uint64_t)rate * 8 + 999) / 1000);
    link->shaper_load_time_tb = now + debt / SUB_MODULO - credit;
    link->shaper_sub_nanotime = credit ? fraction : debt % SUB_MODULO;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] pacing link=%u rate_Bps=%u->%u debt_sub=%llu deadline_tb=%llu now_tb=%llu",
        link->etcp->log_name, link->local_link_id, old_rate, rate, (unsigned long long)debt,
        (unsigned long long)link->shaper_load_time_tb, (unsigned long long)now);
    shaper_arm(link);
    if (was_blocked && !link->shaper_timer) etcp_conn_wake_sender(link->etcp);
}

// Время ожидания окна нужно для сопоставления поданной и принятой скорости.
// При выборе другого пути снимаем ожидание. Одновременный долг шейпера вычитается в adaptive_wait_update.
static void observe_wait(struct ETCP_LINK* link, uint32_t bytes, int selected) {
    struct ETCP_CONN* conn = link->etcp;
    struct adaptive_wait* w = &link->adaptive->wait;
    enum adaptive_block reason = FREE_TX;
    if (!selected && link->initialized && link->link_status && !link->policy_retiring && !link->retry_due_us) {
        if (conn->active_attempts >= 2 * MAX_INFLIGHT_SIZE || link->attempts->count >= MAX_INFLIGHT_SIZE ||
            !etcp_link_data_fits(link, bytes)) reason = WAIT_LIMIT;
        else if (!etcp_link_io_ready(link)) reason = WAIT_IO;
        else if (bytes > link->inflight_lim_bytes || link->inflight_bytes > link->inflight_lim_bytes - bytes)
            reason = link->inflight_lim_bytes == conn->max_inflight ? WAIT_LIMIT : WAIT_WINDOW;
        else if (link->shaper_timer) reason = WAIT_PACER;
    }
    uint64_t due = reason == WAIT_WINDOW && link->shaper_timer ? etcp_pacing_due_us(link) : 0;
    if (w->reason == reason && w->pace_due_us == due) return;
    adaptive_wait_update(w, reason, get_time_us());
    w->pace_due_us = due;
}

// Последний повтор мог уйти через соседний путь. До ACK или RTO уже летящей проверки
// не добавляем к ней даже маленькую DATA, которая поместилась бы в оставшуюся часть окна.
static int data_held(const struct ETCP_LINK* link, unsigned len) {
    if (link->path_check.since_us) {
        // При общей паузе на каждом пути оставляем возможность отправить одну DATA.
        // Как только один из них оживает, на остальных снова требуем свежее эхо.
        if (link->inflight_packets) return 1;
        if ((!link->path_check.granted || get_time_us() >= link->path_check.due_us) && etcp_tx_path_backup(link, len)) return 1;
    }
    if (link->retry_probe) return 1;
    if (!link->adaptive || !link->adaptive->check_us || !link->inflight_packets) return 0;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[L%u] Adaptive wait for outstanding check flight=%u queued=%u",
        link->local_link_id, link->inflight_packets, link->queued_retries);
    return 1;
}

// Минимум inflight среди вмещающих целый DATA; при равенстве начинаем после прошлого выбранного линка.
struct ETCP_LINK* etcp_loadbalancer_select_link(struct ETCP_CONN* etcp, uint32_t data_len, const struct INFLIGHT_PACKET* retry) {
    if (!etcp || !etcp->links) return NULL;
    struct ETCP_LINK* start = etcp->links;
    for (struct ETCP_LINK* l = etcp->links; l; l = l->next)
        if (l == (retry ? retry->last_link : etcp->last_rr_link)) { start = l->next ? l->next : etcp->links; break; }
    struct ETCP_LINK* preferred = NULL;
    uint64_t now = retry ? get_time_us() : 0;
    unsigned healthy = 0, total = 0, untried_healthy = 0, untried_total = 0;
    struct ETCP_LINK* l = start;
    if (retry) do {
        if (!l->initialized || !l->link_status || l->policy_retiring || data_held(l, data_len) || l->retry_due_us || !etcp_link_data_fits(l, data_len))
            continue;
        // Если проверяемый путь остался единственным вмещающим DATA, нельзя
        // ждать изменения окна соседа, у которого нет даже попыток в полёте.
        if (retry->last_link && retry->last_link->path_check.since_us &&
            !l->inflight_packets && l->inflight_lim_bytes < data_len) continue;
        total++;
        int untried = !etcp_packet_link_used(retry, l->local_link_id);
        untried_total += untried;
        if (l->tx_stalled) continue;
        healthy++; untried_healthy += untried;
        // Свежий ACK в последней половине интервала повтора отличает работающий путь
        // от соседа, который ещё только ждёт первого RTO. Среди равных сохраняем обход.
        if (preferred || !untried || l == retry->last_link || !l->data_ack_us || l->data_rto_streak || !etcp_link_io_ready(l) ||
            l->inflight_lim_bytes < data_len || l->inflight_bytes > l->inflight_lim_bytes - data_len ||
            l->attempts->count >= MAX_INFLIGHT_SIZE) continue;
        uint64_t age = now - l->data_ack_us;
        if (age <= etcp_tx_base_rto_us(l) / 2 && (!retry->last_link || age <= etcp_tx_base_rto_us(retry->last_link) / 2) &&
            (!l->shaper_timer || etcp_pacing_due_us(l) <= now + 10000)) preferred = l;
    } while ((l = l->next ? l->next : etcp->links) != start);
    unsigned eligible = healthy ? healthy : total;
    unsigned untried = healthy ? untried_healthy : untried_total;
    struct ETCP_LINK* best = NULL;
    struct ETCP_LINK* link = start;
    do {
        if (link->initialized && link->link_status && !link->policy_retiring && etcp_link_data_fits(link, data_len) &&
            (!data_len || !data_held(link, data_len)) && (!retry || (!link->retry_due_us && (!healthy || !link->tx_stalled))) &&
            (!preferred || untried < 2 || preferred == link) &&
            (!retry || !untried || !etcp_packet_link_used(retry, link->local_link_id))) {
            // В новом обходе прежний путь также ждёт другие допустимые каналы, даже если те временно заняты.
            if (retry && link == retry->last_link && eligible > 1) {
                DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] retry waits seq=%u previous=%u eligible=%u untried=%u DATA=%u",
                    etcp->log_name, retry->seq, link->local_link_id, eligible, untried, data_len);
                break;
            }
            int full = data_len && (etcp->active_attempts >= 2 * MAX_INFLIGHT_SIZE ||
                link->attempts->count >= MAX_INFLIGHT_SIZE || data_len > link->inflight_lim_bytes ||
                link->inflight_bytes > link->inflight_lim_bytes - data_len);
            if (full) { link->cwnd_limited = 1; link->timeline.window_blocks++; }
            else if (!loadbalancer_link_can_send(link)) {
                if (data_len && link->shaper_timer && !link->burst_active) link->timeline.pacing_blocks++;
                else if (data_len) link->timeline.io_blocks++;
            }
            else {
                if (data_len) link->timeline.eligible++;
                if (retry || !best || link->inflight_bytes < best->inflight_bytes) best = link;
                if (retry) break;
            }
        }
        link = link->next ? link->next : etcp->links;
    } while (link != start);
    if (data_len) for (struct ETCP_LINK* l = etcp->links; l; l = l->next)
        if (l->adaptive && !l->closing) observe_wait(l, data_len, best != NULL);
    if (best) {
        if (data_len) best->timeline.chosen++;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] select link=%u DATA=%u inflight=%u/%u", etcp->log_name,
            best->local_link_id, data_len, best->inflight_bytes, best->inflight_lim_bytes);
    }
    return best;
}

// Общий шейпер учитывает только датаграммы, принятые транспортом.
int etcp_loadbalancer_send(struct ETCP_DGRAM* dgram) {
    ETCP_PROFILE_SCOPE(ETCP_PROF_TX_STACK);
    if (!dgram) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "called with NULL dgram");
        return -1;
    }
    
    struct ETCP_CONN* etcp = dgram->link ? dgram->link->etcp : NULL;
    if (!etcp) {
        DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "no ETCP_CONN associated with dgram (link=%p)", (void*)dgram->link);
        return -1;
    }
    
    struct ETCP_LINK* link = dgram->link;
    // Encrypt and send (from etcp_connections.c)
    dgram->line_bytes = 0;
    // На коротком UDP-пути приёмник может начать удерживать ACK ещё до возврата send.
    // Берём метку до передачи в транспорт. При отказе попытка остаётся резервом до отмены.
    uint64_t started = dgram->attempt && link->adaptive ? get_time_us() : 0;
    int send_result = etcp_encrypt_send(dgram);
    if (started && send_result >= 0) dgram->attempt->sent_at_us = started;
    ETCP_PROFILE_STAGE(ETCP_PROF_TX_COMPLETE);
    etcp_tx_complete(dgram, send_result >= 0);
    if (send_result < 0) {
        if (send_result != -2) DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "[%s] encrypt/send failed (%d)", etcp->log_name, send_result);
        memory_pool_free(etcp->instance->pkt_pool, dgram);
        return send_result;
    }
    
    // На UDP учитываем всю датаграмму один раз, включая ACK, шифрование, padding и заголовки линии.
    // Носители без размера на линии сохраняют единицы DATA/RS. Для отдельного ACK берём размер секций.
    if (!dgram->burst_packet && link->bbr_pacing_rate) {
        unsigned paced_bytes = dgram->line_bytes;
        if (!paced_bytes) paced_bytes = dgram->rs_parity_bytes ? dgram->rs_parity_bytes : dgram->payload_len;
        if (!paced_bytes) paced_bytes = dgram->data_len;
        uint64_t now_tb = get_time_tb();
        if (link->shaper_load_time_tb + SHAPER_BURST_DELAY_TB < now_tb) {
            link->shaper_load_time_tb = now_tb - SHAPER_BURST_DELAY_TB; link->shaper_sub_nanotime = 0;
        }
        // Ставка B/s, SUB_MODULO соответствует 0.1 мс, один sub равен 0.1 нс.
        uint64_t tx_sub = ((uint64_t)paced_bytes * 10000000000ULL + link->bbr_pacing_rate - 1) / link->bbr_pacing_rate;
        link->shaper_sub_nanotime += tx_sub;
        link->shaper_load_time_tb += link->shaper_sub_nanotime / SUB_MODULO;
        link->shaper_sub_nanotime %= SUB_MODULO;
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] pacing charge path=%u bytes=%u DATA=%u parity=%u ACK=%u rate_Bps=%u due_us=%llu",
            etcp->log_name, link->local_link_id, paced_bytes, dgram->payload_len, dgram->rs_parity_bytes, dgram->ack_count,
            link->bbr_pacing_rate, (unsigned long long)etcp_pacing_due_us(link));
        shaper_arm(link);
    }
    memory_pool_free(etcp->instance->pkt_pool, dgram);
    return send_result;
}

int loadbalancer_link_can_send(struct ETCP_LINK* link) {
    return link && (!link->shaper_timer || link->burst_active) && etcp_link_io_ready(link);
}

void loadbalancer_link_ready(struct ETCP_LINK* link) {
    if (!link || !link->etcp) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "invalid link (%p)", link);
        return;
    }
    if (link->shaper_timer) {
        DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "link still blocked by shaper");
        return;
    }
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] loadbalancer_link_ready: link=%p links_up=%d initialized=%d tx_state=%d", link->etcp->log_name, (void*)link, link->etcp->links_up, link->etcp->initialized, link->etcp->tx_state);
    if (link->etcp->link_ready_for_send_fn) {
        link->etcp->link_ready_for_send_fn(link->etcp);
    } else {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "no link_ready_for_send_fn set");
    }
}

// Get ETCP link status: 1 = at least one link is up, 0 = all links down or no links
int etcp_loadbalancer_get_link_status(struct ETCP_CONN* etcp) {
    if (!etcp) {
        DEBUG_WARN(DEBUG_CATEGORY_ETCP, "NULL etcp");
        return 0;
    }

    struct ETCP_LINK* link = etcp->links;
    int alive_count = 0;

    while (link) {
        if (link->link_status == 1) {
            alive_count++;
        }
        link = link->next;
    }

    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "[%s] link status check: %d alive links",
                etcp->log_name[0] ? etcp->log_name : "????→????", alive_count);

    return (alive_count > 0) ? 1 : 0;
}

// Shaper timer callback
static void shaper_timer_cb(void* arg) {
    struct ETCP_LINK* link = (struct ETCP_LINK*)arg;
    if (!link) return;
    
    if (debug_should_output(DEBUG_LEVEL_INFO, DEBUG_CATEGORY_ETCP)) {
        uint64_t due = etcp_pacing_due_us(link), now = get_time_us();
        uint64_t late = now > due ? now - due : 0;
        link->tx_report.pacer_callbacks++; link->tx_report.pacer_late_us += late;
        if (late > link->tx_report.pacer_max_late_us) link->tx_report.pacer_max_late_us = late;
    }
    link->shaper_timer = NULL;
    shaper_arm(link);
    if (link->shaper_timer || link->etcp->close_requested) return;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "link=%p now ready", link);
    
    // Notify loadbalancer that link is ready
    loadbalancer_link_ready(link);
}
