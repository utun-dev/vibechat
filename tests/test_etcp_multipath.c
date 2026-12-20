/* Настоящие ETCP/NCD/BBR поверх независимых UDP-каналов. Строгие проверки скорости и пауз при DROP/HOLD.
 * Без аргументов запускает матрицу, с именем — один сценарий. Матрица использует общий event loop для UDP и crypto.
 * internet NAME SEED R LOSS_PM — один стендовый профиль. Параметры и серии описаны в doc/etcp_bbr_validation.md.
 * UTUN_MULTIPATH_CRYPTO_THREADS=N включает внешний транспорт с N crypto-воркерами на направление (N > 0). */
#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <time.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <unistd.h>
#include "etcp.h"
#include "etcp_rs.h"
#include "../src/stream/stream_rs_budget.h"
#include "etcp_api.h"
#include "etcp_session.h"
#include "etcp_loadbalancer.h"
#include "etcp_link_io.h"
#include "node_conn_direct.h"
#include "topo_node.h"
#include "utun_instance.h"
#include "dummynet.h"
#include "test_net.h"
#include "test_clock.h"
#include "../lib/mem.h"
#ifdef ETCP_FOUR_STATE_TEST
#include "etcp_four_state.h"
#elif defined(ETCP_ADAPTIVE_TEST)
#include "etcp_adaptive.h"
#endif

#if defined(ETCP_LEGACY_TEST) || defined(ETCP_FOUR_STATE_TEST)
// Только в контрольных сборках оставляем прежний путь через bbr_main.
int __wrap_adaptive_init(struct ETCP_LINK* link) {
    DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "[%s] comparison bench disables adaptive UDP", link->etcp->log_name);
    return 0;
}
#endif

static void diagnostic_flush(void);
static int diagnostic_flushing, diagnostic_fatal;
static uint16_t path_port(unsigned side, unsigned path);
#define CHECK(x) do { if (!(x)) { \
    DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "FAIL %s:%d: %s", __func__, __LINE__, #x); \
    diagnostic_fatal = 1; if (!diagnostic_flushing) diagnostic_flush(); \
    exit(1); \
} } while (0)
#define PATHS 3
#define TRACE_COUNT 131072
#define CMD 253
#define SAMPLE_MS 4000
#define WARMUP_MS 3000
#define STALL_MS 3000
#define MAX_GAP_US 100000
#define MAX_RTO_LATE_US 20000 // запас на миллисекундный таймер и планирование тестового процесса
#define FAST_LOSS_FIRST_SEQ 2049u
#define FAST_LOSS_SAMPLES 20000u
struct profile { unsigned rtt_ms, kbps, random_ms, loss_permille; }; // Jitter/loss независимы в каждом направлении.
struct message { uint8_t cmd, from, reserved[2]; uint32_t seq; uint64_t enqueued; uint8_t body[1008]; };
enum {
    LATENCY_SOURCE_BPS = 10000000, LATENCY_LINK_KBPS = 50000, LATENCY_LOSS_PERMILLE = 20,
    LATENCY_ONE_WAY_US = 4000, LATENCY_SECONDS = 5,
    LATENCY_WARMUP_PACKETS = LATENCY_SOURCE_BPS / (8 * sizeof(struct message)),
    LATENCY_SAMPLE_PACKETS = LATENCY_SECONDS * LATENCY_SOURCE_BPS / (8 * sizeof(struct message))
};
struct latency_profile {
    uint64_t source_start_us, wire_ready_us[2];
    unsigned control[2], frames[2], dropped[2]; // Индекс — сторона получателя.
    unsigned gap_packets, gap_bytes, repeat_packets, repeat_bytes; // GAP на TX в окне измерения и drain.
    int measuring;
};
enum latency_mode { LATENCY_RTO, LATENCY_GAP, LATENCY_GAP_REPEAT };
struct trace {
    uint64_t first_tx, first_rx, last_tx, retry_ready, first_retry_tx;
    uint64_t queued_us, admitted_us; // Нормализованный фрагмент готов, затем допущен к выбору пути.
    uint32_t first_rto_us, rs_wait_us, rs_send_us; // Прогноз профиля и фактическое ожидание до отправки нужных символов.
    uint64_t rs_base, rs_repaired; // Пачка первой попытки и момент постановки ACK на RX для сверки с прогнозом.
    uint32_t attempts, path_history; // последние16 принятых отправок, по2 бита на номер тестового канала
    uint16_t last_number, first_number, first_rx_number;
    uint8_t first_path, last_path, restored; // restored — принятый RS уже закрыл этот логический seq.
};
struct recovery_stats {
    uint64_t rto_count, retry_count, rto_late_us, rebased_us, ready_wait_us, transit_extra_us;
    uint32_t late_seq, ready_seq, transit_seq;
    unsigned fresh_stalled; // Первые отправки DATA по пути, который уже объявлен зависшим.
};
struct retry_choice {
    uint64_t elapsed_us;
    uint32_t seq, attempt, previous, selected, healthy, initialized, up, pacing, full, inflight, cwnd, total_attempts;
};
struct endpoint {
#ifdef ETCP_FOUR_STATE_TEST
    struct four_state control[PATHS]; // Независимые измерения каждого физического пути.
#endif
    struct UTUN_INSTANCE* inst;
    struct NODE_CONN_DIRECT* owner;
    struct ETCP_CONN* conn;
    struct ETCP_SOCKET* sockets[PATHS];
    unsigned sent, received;
    uint64_t bytes, last_delivery, max_gap, max_latency, latency_hist[10001], samples;
    uint64_t max_latency_enqueued, max_latency_delivered, max_latency_trigger_tx;
    uint32_t max_latency_msg, max_latency_fragment, max_latency_trigger, max_latency_attempts, max_latency_paths;
};
struct path_stats { uint64_t data, retries, rx_unique; };
static struct UASYNC* ua;
static const char* case_name;
static struct endpoint ep[2];
static struct dummynet* channels[PATHS];
static struct profile profiles[PATHS];
static struct trace default_traces[2][TRACE_COUNT];
static struct trace* traces[2] = {default_traces[0], default_traces[1]};
static unsigned trace_limit = TRACE_COUNT, series_reverse_kbps, series_burst, series_remaining, series_dropped, series_ordinal;
static unsigned ack_bursts; // При series_burst > 1 теряем три серии обратных датаграмм с ACK через 2, 6 и 10 секунд.
static struct path_stats traffic[2][PATHS];
static unsigned path_count, failures, enabled_mask, bidirectional, low_load, measuring;
static unsigned crypto_threads;
static unsigned source_period_us = 10000; // Интервал сообщений разреженного источника.
static unsigned sample_ms = SAMPLE_MS; // UTUN_MULTIPATH_SAMPLE_MS=1000..60000; только скоростные замеры
static uint64_t started, next_message[2], measure_start, fault_start;
static uint32_t fault_seq;
static unsigned fault_trace_count;
static int log_bbr_samples;
static int wifi_jitter_budget; // Только контрольный прогон: добавить 2*DATA jitter к порогу RTT в STARTUP.
static unsigned input_delay_tb, pending_inputs; // Задержка доставки RX из transport в ядро, без остановки uasync.
static uint64_t sample_logged[2][PATHS];
static struct recovery_stats recovery;
// Одна пауза в 8.5. Прогресс непрерывной доставки виден и после удаления попыток по RTO.
static struct {
    uint32_t from, through, seen;       // ACK_TILL перед снятием паузы, последняя отправленная DATA и текущий ACK_TILL.
    unsigned advances;                 // Число датаграмм с продвижением до подтверждения всей старой серии.
    uint64_t start, first, last, gap;  // Снятие паузы, первое и последнее продвижение, наибольшая пауза между ними.
    uint64_t retries, after_first;     // Счётчик повторов на первом ответе и приращение к концу старой серии.
    uint64_t serial;                   // Последняя физическая попытка до возврата сети. 0 после отчёта, охватившего её номер.
    unsigned report;                   // Следующий слот истории потерь для сверки с фактическими отправками стенда.
} thaw;
// Сценарии recovery.py. Для сверки отдельно фиксируем наблюдения отправителя и физические приходы у пира.
enum recovery_fault { NET_RUN, NET_HOLD, NET_DROP, NET_ACK_LOSS, NET_FIRST, NET_MIDDLE, NET_LAST, NET_SINGLE,
                      NET_HOLD_DATA, NET_HOLD_ACK };
static struct {
    FILE* file;                       // Общий журнал попыток и обратной связи.
    int detail;                       // UTUN_MULTIPATH_CAUSES добавляет очереди DATA и выдачу сообщений в прямом направлении.
    unsigned fault, ack, report;      // Условие опыта, наличие ACK в датаграмме и индекс очередного LOSS_REPORT.
    uint32_t drop_seq;                // Единственная исходная DATA для точечной потери.
    uint64_t sample;                  // Крайняя попытка с новой точкой RX в этой датаграмме.
    unsigned reply[PATHS];            // Число принятых ACK_REQUEST до ближайшей отправки ACK на том же пути.
} recovery_log;

// Время от начала опыта. В полях после события записываем идентификатор, физический номер и значение счётчика.
static void recovery_event(const char* event, uint64_t id, uint64_t serial, uint64_t value) {
    CHECK(fprintf(recovery_log.file, "%llu,%s,%llu,%llu,%llu\n", (unsigned long long)(get_time_us()-started), event,
        (unsigned long long)id, (unsigned long long)serial, (unsigned long long)value) > 0);
}

#ifdef ETCP_ADAPTIVE_TEST
// Вызовы из etcp_tx.c включают ACK_REPEAT. Общий ACK_TILL учитываем целиком после разбора датаграммы.
void __real_etcp_ack_recv(struct ETCP_CONN*, uint32_t);
void __wrap_etcp_ack_recv(struct ETCP_CONN* conn, uint32_t seq) {
    if (!recovery_log.file || conn != ep[0].conn) { __real_etcp_ack_recv(conn, seq); return; }
    uint32_t count = conn->ack_packets_count;
    __real_etcp_ack_recv(conn, seq);
    if (count != conn->ack_packets_count) recovery_event("delivered", seq, 0, 0);
}

static void recovery_rto(struct ETCP_CONN* conn, uint32_t seq, uint16_t attempt, int logical_acked) {
    CHECK(conn == ep[0].conn);
    recovery_event("rto", etcp_tx_attempt_id(seq, attempt), 0, logical_acked);
}
#endif

/* retransmit_cb выбирает один RTO на весь проход. Уже при снятии первой попытки
 * он может поднять RTO для следующего прохода. Фиксируем границу до вызова. */
#ifdef ETCP_ADAPTIVE_TEST
// Состояние наблюдаем у отправителя независимо от того, успела ли уже
// альтернативная копия закрыть долг приложения. Номер пути определяем по порту.
enum path_fault { FREEZE_PATH, DROP_PATH, DROP_SERIES, DROP_ACK_SERIES, HALF_DUPLEX_LOSS, SIZE_LOSS, DROP_BOTH, FREEZE_BOTH, PAUSE_LOOP };
static struct {
    enum path_fault kind;
    unsigned active, injecting, remaining, drops, checks, large, trials, echoes, check_bytes;
    unsigned stalled[2], checking[2], stalls[2], starts[2], resumed[2], fallback, unsafe;
    unsigned backoff[2];
    uint64_t first_stall, restored, first_ack[2], last_drop, first_drop;
} path_test;

static void sample_path(struct ETCP_LINK* link) {
    if (!path_test.active || link->etcp != ep[0].conn) return;
    unsigned p = ss_get_port(&link->remote_addr) == path_port(0, 1);
    unsigned checking = !!link->path_check.since_us;
    if (checking && !path_test.checking[p]) path_test.starts[p]++;
    if (link->tx_stalled && !path_test.stalled[p]) {
        path_test.stalls[p]++;
        if (p && !path_test.first_stall) path_test.first_stall = get_time_us();
    }
    if (link->adaptive && link->adaptive->rto_backoff_us > path_test.backoff[p]) path_test.backoff[p] = link->adaptive->rto_backoff_us;
    path_test.stalled[p] = link->tx_stalled;
    path_test.checking[p] = checking;
}

static int path_packet(struct ETCP_DGRAM* pkt, struct ETCP_LINK* link, int sending, int side, int path) {
    if (sending && !side) {
        sample_path(link);
        if (pkt->attempt && path_test.restored) path_test.resumed[path]++;
        if (path && pkt->path_check) {
            path_test.checks++;
            path_test.large += pkt->data_len > 800;
            path_test.check_bytes += pkt->line_bytes;
        }
        if (pkt->attempt && link->path_check.since_us) {
            if (link->path_check.granted) path_test.trials += path == 1;
            else {
                // Проверяем фактическую доступность соседнего пути. Общий цикл может
                // замереть и в опыте, где эмулятор намеренно отключил лишь один канал.
                const struct ETCP_LINK* other = link == ep[0].conn->links ? link->next : ep[0].conn->links;
                CHECK(other && other != link);
                int reserve = other->initialized && other->link_status && !other->closing && !other->policy_retiring &&
                    !other->path_check.since_us && !other->tx_stalled && etcp_link_data_fits(other, pkt->payload_len) &&
                    (other->inflight_packets || other->inflight_lim_bytes >= pkt->payload_len);
                int unsafe = reserve || link->inflight_packets != 1;
                path_test.unsafe += unsafe;
                if (++path_test.fallback <= 2 || unsafe)
                    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "PATH fallback %s path=%d seq=%u flight=%u other_up=%u other_check=%u "
                        "other_stalled=%u other_window=%u reserve=%u elapsed_us=%llu", case_name, path, pkt->attempt->seq,
                        link->inflight_packets, other->link_status, !!other->path_check.since_us, other->tx_stalled,
                        other->inflight_lim_bytes, reserve, (unsigned long long)(get_time_us()-measure_start));
            }
        }
    }
    if (sending && side && path && pkt->path_echo) path_test.echoes++;
    if (sending || !path || !path_test.injecting) return 0;
    if (path_test.remaining && side == (path_test.kind == DROP_SERIES)) path_test.remaining--;
    else if (path_test.kind != SIZE_LOSS || !side || pkt->data_len <= 800) return 0;
    path_test.last_drop = get_time_us();
    if (!path_test.drops++) path_test.first_drop = path_test.last_drop;
    return 1;
}
#endif

static int watch_fault_timer;
static timeout_callback_t data_timer;
static struct ETCP_LINK* expiring_link;
static uint32_t expiring_rto_us;

// Сокращение RTO может назначить таймер на уже прошедшее время. Отдельно
// измеряем это смещение и задержку действительно запланированного пробуждения.
static uint64_t armed_us[2][256], expiring_due_us;

static void observe_data_timer(void* arg) {
    struct ETCP_LINK* link = arg;
    CHECK(!expiring_link);
    expiring_link = link;
    expiring_rto_us = etcp_tx_rto_us(link);
    expiring_due_us = armed_us[link->etcp->instance == ep[1].inst][link->local_link_id];
    if (expiring_due_us < link->retrans_deadline_us) expiring_due_us = link->retrans_deadline_us;
    data_timer(arg);
#ifdef ETCP_ADAPTIVE_TEST
    sample_path(link);
#endif
    expiring_link = NULL;
}

void* __real_uasync_set_timeout(struct UASYNC*, int, void*, timeout_callback_t, const char*);
void* __wrap_uasync_set_timeout(struct UASYNC* loop, int delay, void* arg, timeout_callback_t callback, const char* name) {
    if (watch_fault_timer && name && !strcmp(name, "etcp_attempt_rto")) {
        CHECK(callback && (!data_timer || data_timer == callback));
        struct ETCP_LINK* link = arg;
        armed_us[link->etcp->instance == ep[1].inst][link->local_link_id] = get_time_us();
        data_timer = callback;
        callback = observe_data_timer;
    }
    return __real_uasync_set_timeout(loop, delay, arg, callback, name);
}

// В сценариях internet только один путь. Входящие parity учитываем на границах тех же RX-счётчиков, что использует BBR.
static unsigned internet_reverse, reverse_loss, adaptive_rs;
static int mixed_messages; // На коротких путях проверяем обрамление и сериализацию разных размеров DATA.
static unsigned internet_source_kbps; // Скорость приложения в парных пробах. Ноль — постоянная загрузка.
static FILE* delivery_file; // Стенд требований. Время выпуска и сборки кадров, исходы переданных блоков RS.
static unsigned feed_limit = 4;
static struct ETCP_LINK* split_links[2]; // Только опыт с принудительной равной долей новых DATA.
static unsigned path_fresh[PATHS], rx_highest, rx_reordered, rx_originals;
#define DELIVERY_FPS 30u

// Нумерация сообщений и кадров с единицы. Весь кадр готов сразу, средний битрейт задаёт источник.
static uint64_t delivery_frame(uint64_t number) {
    uint64_t work = number * sizeof(struct message) * 8000 * DELIVERY_FPS;
    return 1 + (work - 1) / (internet_source_kbps * UINT64_C(1000000));
}
static struct {
    struct stream_rs_budget budget;
    uint64_t next_us, rise_us, fall_us, ready, peak_ms, drained_us;
    unsigned enabled, feedback, changes, rollbacks, forward_cuts; // Биты опыта 1 — спрос приложения, 2 — задержка RX.
    uint64_t first_cut_ms;
} source_load;
// Один путь в internet. Засекаем выпуск первой parity и первое восстановление по часам общего стенда.
static uint64_t rs_first_parity_us, rs_repair_sum_us, rs_first_count;
// Сопоставляем прогноз TX с первыми восстановлениями исходной попытки. Базу пути измеряем
// по дошедшим напрямую DATA тех же профилей, включая сериализацию и очередь эмулятора.
// Для первых K разных символов на RX запоминаем, когда последний из них покинул TX.
// Номер группы проверяется при каждом доступе, включая завершение асинхронного декодирования.
// После досрочного закрытия расстояние между базами может быть меньше K. Храним те же 4096 физических номеров.
#define RS_FLIGHT_WINDOW (512 * ETCP_RS_MIN_K)
static struct rs_flight {
    uint64_t base, last_tx, ready_rx, sent[ETCP_RS_MAX_K + ETCP_RS_MAX_R];
    unsigned received;
    uint32_t prediction;
} rs_flights[RS_FLIGHT_WINDOW];
static struct rs_comparison {
    uint64_t matched, estimate_us, send_us, observed_us, direct, transit_us;
    uint64_t timely, decode_us, ack_count, ack_us, retry_count, retry_lead_us;
    uint64_t originals, original_lead_us, original_estimate_us, original_send_us;
} rs_comparison;
static uint64_t parity_out[2]; // Суммарная отправка RS за весь опыт.
static struct rx_observation {
    uint64_t link_id;
    uint32_t epoch;
    uint64_t parity, feedback, at_point; // RS, отдельные ACK и их сумма на границе последней DATA/RS этой эпохи.
} rx_observed[2];
static unsigned trial_seed, fast_loss_permille, fast_loss_gap_packets;
static int fast_loss_active, fast_loss_disabled;
static unsigned fast_loss_delay_us;
static uint64_t fast_loss_start_us;

// Сверяем первый RTO исходной DATA с точным ACK той же попытки на общем времени стенда.
// ACK_REPEAT и ACK_TILL могут освободить логическую DATA раньше, это отдельный счётчик.
struct fast_ack_trace {
    uint64_t sent, arrived, timeout;
    uint32_t hold_us;
};
static struct fast_ack_trace fast_acks[FAST_LOSS_SAMPLES];
static unsigned fast_ack_compact, fast_ack_full, fast_ack_after_delivery;
static uint64_t fast_ack_wire;

static void fast_loss_timeout(struct ETCP_CONN* conn, uint32_t seq, uint16_t attempt, int logical_acked) {
    CHECK(conn == ep[0].conn);
    if (logical_acked) fast_ack_after_delivery++;
    unsigned i = seq - FAST_LOSS_FIRST_SEQ;
    if (i < FAST_LOSS_SAMPLES && attempt == traces[0][seq].first_number)
        fast_acks[i].timeout = get_time_us();
}
static struct latency_profile* latency_profile;
static int gap_repeats_disabled;
static uint32_t fault_rto_us[PATHS]; // максимум RTO каждого пути с начала отказа, независимо от измеренной паузы
static uint32_t rx_trigger[2]; // DATA, разбор которого сейчас разблокировал выдачу сообщения
static unsigned fault_paths;
static struct retry_choice retry_choices[4096]; // выводим после замера, чтобы I/O лога не менял выбор pacer
static unsigned retry_choice_count, retry_choice_dropped;
static FILE* csv;
static struct {
    const struct bbr* model;
    unsigned accepted, forward_queue, flight_recoveries, rejected_by_queue;
    uint64_t first_probe_tb; // Первая открытая проба с начала измерения роста полосы.
} cruise_events;
static const char* pubkeys[2] = {
    "7c3bfd8ea1410a9b3d979f56743ca8cd7f52a6e33c7bdcd3cd56163e11b6274f",
    "7eed321823c7cb73564d958d516c37d7cb4b2455b6222cd5a0aab5b6bdcacb5d"
};
static const char* privkeys[2] = {
    "704f2e012c8fa8768130cb0f988a997dccb628372bc5ceccacc78dcbfec5916f",
    "38240cb82199e504686507f11f6eaa4f740fde6f0c425c495e49a523019a5d68"
};

/* Все прогоны сохраняются в CSV. Интервал 10 мс, запись после каждого стенда и при ошибке.
 * Пики наблюдаются на TX/RX/ACK/выборе пути. UTUN_MULTIPATH_DIAG и UTUN_MULTIPATH_DIAG_MS задают файл и период. */
struct diagnostic_interval {
    uint32_t data_min_line, data_max_line, short_data; // Размер на линии, короткие DATA меньше 800 байт.
    uint64_t line_starts, line_wait_us, line_peak_us; // До начала сериализации, без распространения и времени самого кадра.
    uint64_t tx_data, fresh_rx, data_packets, retries, ack_only_packets, ack_only_wire, piggy_packets, piggy_bytes;
    uint64_t ack_entries, ack_delay_sum, ack_delay_max, ack_only_entries, ack_only_delay_sum, early_ack_entries;
    uint64_t repeat_bytes, repeat_piggy, repeat_retired; // На TX секции и их часть в DATA. На RX закрытые ими попытки.
    uint64_t other_ack_bytes; // Дополнительные записи ACK и ACK_REPEAT в служебных датаграммах и parity.
    uint64_t ordinary_ack_packets, early_ack_packets; // молодые entries допустимы в пакете, где старейший ACK уже готов
    uint64_t ack_bytes, rs_parity, filler, retry_bytes, plain_bytes;
    uint64_t retry_line, parity_line;
    uint64_t parity_rx;
    unsigned rs_repairs, rs_first, rs_active; // ACK ремонта поставлен в очередь, ремонт пришёл первым, исходная попытка ещё активна.
    unsigned rate_wait;
    uint64_t first_sends, admission_us, ready_us, admission_max, ready_max;
    uint64_t input_packets, input_sum_us; // От ранней метки приёма до обработки ETCP.
    uint64_t control_packets, samples, limited, app_limited;
    uint64_t bbr_lost_bytes, target_cuts, model_cuts;
    uint64_t rtt_min, rtt_max, rtt_sum, rtt_samples, searches, window_blocked, pacer_blocked, observations;
    uint32_t flight_min, flight_max, cwnd_min, cwnd_max, send_max, ack_max;
    int64_t debt_min_us, debt_max_us;
};
struct timeline_counts {
    uint64_t generation, acked, wire_tx, wire_rx, data_rx, loss_rto, loss_gap, loss_rs;
    uint64_t window, pacing, io, eligible, chosen;
    uint64_t wait[4], pauses, resumes;
    unsigned epoch;
};
struct diagnostic_sample {
    const char* phase;
    uint64_t time_us, interval_us, wire_bytes, channel_received, channel_lost, channel_dropped, app_bytes, ack_age_us, attempt_age_us;
    uint64_t pacer_ready_us;
    uint64_t queue_bytes[5];
    unsigned queue_count[5], side, path, fresh, retries, pending_bytes, normalizer_bytes, normalizer_waiter, normalizer_flush;
    unsigned unacked, budget, flight, attempts, cwnd, pace, mode, cycle, min_rtt, rtt, jitter, rto, bw;
    unsigned ack_count, ack_timer, ack_till, urgent_ack, pacer_timer, burst, stalled, rto_streak;
    unsigned channel_pending, channel_peak, fragment_head, send_head;
    uint64_t queue_delay_sum, channel_sent, app_delta, rx_drift;
    unsigned rx_threshold, rx_clear, rx_high, rx_low, rx_ref_generation;
    unsigned measured_tx, measured_rx, error_Bps, brake_pm, predictions, matches, recovering;
    uint32_t forward_ref, forward_delay, forward_jitter, forward_marks, safe_rate, safe_cwnd;
    uint64_t echo_us; // Получение последнего TIMESTAMP относительно начала опыта, 0 до первого ответа.
    unsigned echo_rtt_us, echo_tx_tb; // RTT и разность часов RX пира − TX локально, счётчик по модулю 65536.
    unsigned rs_k, rs_r, paced_recovery;
    uint32_t filtered_rate, filter_window, filter_span, filter_spread, filter_variation;
    unsigned filter_spread_samples, filter_variation_samples;
    unsigned bbr_bw_hi[2], bbr_bw_lo, bbr_inflight_hi, bbr_inflight_lo, bbr_ack_extra[2], bbr_ack_phase;
    uint64_t rto_total;
    struct bbr_cwnd_snapshot bbr_window;
    struct ETCP_ACK_TIMING ack_timing;
    unsigned app_suspended, app_resume, fragment_suspended, fragment_resume, waiter_deferred;
    unsigned tx_state, tx_scheduled, tx_delayed, tx_running, active_attempts, next_seq, peer_till, local_till;
    uint64_t channel_delay_max_us;
    int64_t debt_us;
    struct timeline_counts delta;
    const char* bbr_phase;
    struct profile settings;
    unsigned channel_emulated;
    struct diagnostic_interval stats;
};
static FILE *diagnostic_file, *checks_file, *events_file;
static FILE* flow_file; // UTUN_MULTIPATH_FLOW — времена выпуска, границы окон, старт и переходы в DOWN.
static FILE* attempts_file; // UTUN_MULTIPATH_ATTEMPTS — все попытки, без дискретизации диагностических снимков.
static uint64_t last_timing[2][PATHS];
enum { VIDEO_FPS = 60, VIDEO_SECONDS = 45 };
static unsigned video_seed, video_frames, video_due;
static unsigned video_jitter_us; // Ширина диапазона добавки на оба направления вместе.
static unsigned video_probes, video_gentle, video_deeper, video_confirmed;
static int video_realtime, video_bimodal;
static uint64_t video_wire_ready[2];
static struct {
    unsigned end[VIDEO_SECONDS * VIDEO_FPS]; // Число сообщений до конца каждого условного кадра включительно.
    unsigned received, gaps;
    uint64_t last_us, max_step_us, delay_us[VIDEO_SECONDS * VIDEO_FPS];
    unsigned serial[2], packets[2], samples[2], min_us[2]; // Выбор задержки и фактические группы RTT по ACK одного линка.
    unsigned max_base_us, last_packet, reordered;
} video_delivery;
static int rtt_baseline; // Контрольный прогон без использования подтверждения при истечении минимума.
static uint64_t prior_app_bytes[2];
// Порт стенда переживает замену линка. Нумерация решений принадлежит экземпляру BBR.
struct decision_cursor { uint64_t generation, epoch, seq; };
static struct decision_cursor decisions[2][PATHS];
struct queued_fragment { const void* data; uint64_t at_us; };
static struct queued_fragment* queued_fragments[2];
static unsigned queued_count[2], queued_capacity[2];
static const char* last_wait[2][PATHS];
static uint64_t last_wait_us[2][PATHS];
static struct diagnostic_sample* diagnostic_rows; // Один стенд в памяти. После flush освобождаем.
static unsigned diagnostic_capacity, diagnostic_trial, diagnostic_initial_failures;
static struct timeline_counts diagnostic_prior_counts[2][PATHS];
static struct diagnostic_interval diagnostic_stats[2][PATHS];
static struct dummynet_stats diagnostic_previous[2][PATHS];
static unsigned diagnostic_count, diagnostic_active, diagnostic_period_us = 25000;
static uint64_t diagnostic_last_us;

static uint64_t max_wait_us[2][PATHS];

static void record_wait(struct dummynet* dn, int direction, uint64_t queued_us, uint64_t wait_us, size_t bytes) {
    unsigned path = 0;
    while (path < path_count && channels[path] != dn) path++;
    CHECK(path < path_count);
    if (wait_us > max_wait_us[direction][path]) max_wait_us[direction][path] = wait_us;
    if (diagnostic_active) {
        struct diagnostic_interval* d = &diagnostic_stats[direction][path];
        d->line_starts++;
        d->line_wait_us += wait_us;
        if (d->line_peak_us < wait_us) d->line_peak_us = wait_us;
    }
    if (!attempts_file) return;
    CHECK(fprintf(attempts_file, "%u,%s,%d,%u,queue,%llu,0,%zu,0,0,0,0,0,0,0,0,%llu,0,0\n",
        diagnostic_trial, case_name, direction, path, (unsigned long long)queued_us, bytes, (unsigned long long)wait_us) > 0);
}

/* Состояние pacer в микросекундах: отрицательное значение — накопленный кредит, положительное — долг. */
static int64_t diagnostic_debt(const struct ETCP_LINK* link) {
    return ((int64_t)link->shaper_load_time_tb - (int64_t)get_time_tb()) * 100 + (int64_t)(link->shaper_sub_nanotime / 10000);
}

static void diagnostic_observe(struct diagnostic_interval* d, const struct ETCP_LINK* link) {
    uint32_t flight = link->inflight_bytes, cwnd = link->inflight_lim_bytes;
    int64_t debt = diagnostic_debt(link);
    if (!d->observations || flight < d->flight_min) d->flight_min = flight;
    if (!d->observations || cwnd < d->cwnd_min) d->cwnd_min = cwnd;
    if (!d->observations || debt < d->debt_min_us) d->debt_min_us = debt;
    if (!d->observations || debt > d->debt_max_us) d->debt_max_us = debt;
    if (flight > d->flight_max) d->flight_max = flight;
    if (cwnd > d->cwnd_max) d->cwnd_max = cwnd;
    if ((unsigned)link->etcp->input_send_q->count > d->send_max) d->send_max = link->etcp->input_send_q->count;
    if ((unsigned)link->ack_q->count > d->ack_max) d->ack_max = link->ack_q->count;
    d->observations++;
}

static struct timeline_counts timeline_counts(const struct ETCP_LINK* l) {
    return (struct timeline_counts){.generation=l->diagnostic_id, .epoch=l->timeline.epoch, .acked=l->acked_bytes,
        .wire_tx=l->diagnostic_wire_tx_bytes, .wire_rx=l->diagnostic_wire_rx_bytes, .data_rx=l->rx_data_bytes,
        .window=l->timeline.window_blocks, .pacing=l->timeline.pacing_blocks, .io=l->timeline.io_blocks,
        .eligible=l->timeline.eligible, .chosen=l->timeline.chosen, .loss_rto=l->timeline.loss_rto, .loss_gap=l->timeline.loss_gap, .loss_rs=l->timeline.loss_rs};
}

static struct diagnostic_interval* diagnostic_for(const struct ETCP_LINK* link) {
    if (!diagnostic_active) return NULL;
    unsigned side = link->etcp->instance == ep[1].inst;
    for (unsigned p = 0; p < path_count; p++)
        if ((enabled_mask & (1u << p)) && ss_get_port(&link->remote_addr) == path_port(side, p)) {
            struct diagnostic_interval* d = &diagnostic_stats[side][p];
            diagnostic_observe(d, link); return d;
        }
    return NULL;
}

/* Синхронно фиксируем реальное решение, в том числе тайм-аут между ACK. */
static void diagnostic_decision(struct ETCP_LINK* l, const char* kind, const char* reason, const char* from,
                                const char* to, const struct bbr_rate_sample* rs, unsigned before, unsigned after, uint64_t at_us) {
    unsigned side = l->etcp->instance == ep[1].inst, path = 0;
    while (path < path_count && (!(enabled_mask & (1u << path)) || ss_get_port(&l->remote_addr) != path_port(side, path))) path++;
    CHECK(path < path_count);
    const struct bbr* b = l->bbr;
    const struct bbr_rate_sample empty = {0};
    if (!rs) rs = &empty;
    unsigned wait = !strcmp(kind, "wait");
    uint64_t value = wait ? b->diag_value : 0, threshold = wait ? b->diag_limit : 0;
#ifdef ETCP_ADAPTIVE_TEST
    if (!strcmp(reason, "rtt-confirmed")) {
        value = l->adaptive->recovered_bytes;
        threshold = 3*l->etcp->normalizer->frag_size;
    }
#endif
    if (!strcmp(kind, "bootstrap") && rs->bootstrap_rx_pair.reason && !strcmp(rs->bootstrap_rx_pair.reason, "tx-gap")) {
        value = rs->bootstrap_rx_pair.tx_us; threshold = ETCP_BOOTSTRAP_TRAIN_GAP_US;
    }
    CHECK(fprintf(events_file, "%u,%s,%x,%llu,%u,%u,%s,%s,%s,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu,"
        "%s,%llu,%llu,%s,%llu,%llu,%u,%u,%u,%u,%s,%u,%s\n",
        diagnostic_trial, case_name, enabled_mask, (unsigned long long)(at_us >= started ? at_us-started : 0), side, path, kind, reason, from, to,
        before, after, b->udp.safe_rate, b->udp.safe_cwnd, b->udp.step_rate, b->udp.drain_rate, rs->forward_rate,
        rs->data_to_ack_us, rs->forward.marks, rs->forward.delay_us, rs->forward.jitter_us, b->min_rtt_us, rs->rtt_us, rs->bootstrap_rate,
        (unsigned long long)value, (unsigned long long)threshold,
        rs->bootstrap_rx_pair.reason ? rs->bootstrap_rx_pair.reason : "", (unsigned long long)rs->bootstrap_rx_pair.tx_us,
        (unsigned long long)rs->bootstrap_rx_pair.rx_us, rs->bootstrap_entry_pair.reason ? rs->bootstrap_entry_pair.reason : "",
        (unsigned long long)rs->bootstrap_entry_pair.tx_us, (unsigned long long)rs->bootstrap_entry_pair.rx_us, rs->acked_bytes,
        rs->interval_us, rs->data_pending, rs->loss_sources, rs->forward_rate_reason ? rs->forward_rate_reason : "", !!rs->forward_sent_tb,
        bbr_rx_source_name(rs)) > 0);
}

/* Между двумя ACK возможен самостоятельный тайм-аут. Каждую запись читаем один раз по её исходной метке.
 * Только события текущего вызова bbr_main получают входные измерения этого ACK. */
static void diagnostic_bbr_events(struct ETCP_LINK* l, unsigned side, unsigned path, uint64_t ack_start, const struct bbr_rate_sample* sample) {
    const struct bbr* b = l->bbr;
    struct decision_cursor* reader = &decisions[side][path];
    if (reader->generation != l->diagnostic_id || reader->epoch != l->timeline.epoch) {
        DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "BBR log reset side=%u path=%u generation=%llu epoch=%llu prior_seq=%llu next_seq=%llu",
            side, path, (unsigned long long)l->diagnostic_id, (unsigned long long)l->timeline.epoch,
            (unsigned long long)reader->seq, (unsigned long long)b->diag_seq);
        *reader = (struct decision_cursor){l->diagnostic_id, l->timeline.epoch, 0};
        last_wait[side][path] = NULL;
        last_wait_us[side][path] = last_timing[side][path] = 0;
        diagnostic_decision(l, "path", "reset", "RESET", bbr_diag_phase_name(bbr_diagnostic_phase(b)), NULL, 0, l->inflight_lim_bytes, get_time_us());
    }
    uint64_t* cursor = &reader->seq;
    CHECK(b->diag_seq >= *cursor && b->diag_seq - *cursor <= BBR_DIAG_HISTORY);
    while (*cursor < b->diag_seq) {
        uint64_t n = (*cursor)++;
        const struct bbr_diag_event* e = &b->diag_history[n % BBR_DIAG_HISTORY];
        if (b == cruise_events.model) {
            if (!cruise_events.first_probe_tb && e->to == BBR_DIAG_CRUISE_PROBE) cruise_events.first_probe_tb = e->at_tb;
            if (!l->adaptive && e->reason == BBR_DIAG_PROBE_ACCEPTED) cruise_events.accepted++;
            if (e->reason == BBR_DIAG_FORWARD_QUEUE) cruise_events.forward_queue++;
            if (e->from == BBR_DIAG_CRUISE_PROBE && (e->reason == BBR_DIAG_FORWARD_QUEUE || e->reason == BBR_DIAG_PROBE_QUEUE_GUARD))
                cruise_events.rejected_by_queue++;
        }
        diagnostic_decision(l, "bbr", bbr_diag_reason_name(e->reason), bbr_diag_phase_name(e->from), bbr_diag_phase_name(e->to),
            n >= ack_start ? sample : NULL, e->cwnd_before, e->cwnd_after, e->at_tb * 100);
    }
}

/* Общие очереди соединения повторяются в строках его линков; интервальные счётчики относятся к одному пути. */
static void diagnostic_snapshot(const char* phase) {
    if (!diagnostic_active) return;
    uint64_t now = get_time_us();
    if (now == diagnostic_last_us) return;
    for (unsigned side = 0; side < 2; side++) for (struct ETCP_LINK* l = ep[side].conn->links; l; l = l->next) {
        struct diagnostic_interval* d = diagnostic_for(l);
        if (!d) continue;
        unsigned p = (unsigned)(d - diagnostic_stats[side]);
        diagnostic_bbr_events(l, side, p, UINT64_MAX, NULL);
        if (diagnostic_count == diagnostic_capacity) {
            unsigned cap = diagnostic_capacity ? 2 * diagnostic_capacity : 1024;
            struct diagnostic_sample* rows = u_realloc(diagnostic_rows, cap * sizeof(*rows)); CHECK(rows);
            diagnostic_rows = rows; diagnostic_capacity = cap;
        }
        struct diagnostic_sample* s = &diagnostic_rows[diagnostic_count];
        memset(s, 0, sizeof(*s));
        struct ETCP_CONN* c = l->etcp;
        struct PKTNORM* pn = c->normalizer;
        const struct ll_queue* queues[] = {c->send_input_q, c->input_queue, c->input_send_q, c->input_wait_ack, c->recv_q};
        s->phase = phase; s->time_us = now - started; s->interval_us = now - diagnostic_last_us; s->side = side; s->path = p;
        for (unsigned q = 0; q < 5; q++) { s->queue_count[q] = queues[q]->count; s->queue_bytes[q] = queues[q]->total_bytes; }
        for (struct ll_entry* e = c->input_send_q->head; e; e = e->next)
            if (((struct INFLIGHT_PACKET*)e)->last_attempt_id) s->retries++; else s->fresh++;
        s->normalizer_bytes = pn->data_ptr; s->normalizer_waiter = !!pn->input_waiter_handle.internal;
        s->waiter_deferred = !!pn->input_waiter_handle.call_soon_id;
        s->normalizer_flush = !!pn->flush_timer; s->pending_bytes = pn->pending ? pn->pending->len - pn->pending_in_ptr : 0;
        s->app_suspended = !!c->send_input_q->callback_suspended; s->app_resume = !!c->send_input_q->resume_work.ua;
        s->fragment_suspended = !!c->input_queue->callback_suspended; s->fragment_resume = !!c->input_queue->resume_work.ua;
        s->tx_state = c->tx_state; s->tx_scheduled = c->tx_token != NULL; s->tx_delayed = c->tx_delayed;
        s->tx_running = c->tx_running; s->active_attempts = c->active_attempts;
        s->next_seq = c->next_tx_id; s->peer_till = c->rx_ack_till; s->local_till = c->last_delivered_id;
        s->unacked = c->unacked_bytes; s->budget = c->optimal_inflight;
        s->flight = l->inflight_bytes; s->attempts = l->inflight_packets; s->cwnd = l->inflight_lim_bytes; s->pace = l->bbr_pacing_rate;
        s->mode = l->bbr->mode; s->cycle = l->bbr->cycle_idx; s->min_rtt = l->bbr->min_rtt_us;
        s->bbr_bw_hi[0] = l->bbr->bw_hi[0]; s->bbr_bw_hi[1] = l->bbr->bw_hi[1]; s->bbr_bw_lo = l->bbr->bw_lo;
        s->bbr_inflight_hi = l->bbr->inflight_hi; s->bbr_inflight_lo = l->bbr->inflight_lo;
        s->bbr_ack_extra[0] = l->bbr->extra_acked[0]; s->bbr_ack_extra[1] = l->bbr->extra_acked[1];
        s->bbr_ack_phase = l->bbr->ack_phase; s->bbr_window = l->bbr->cwnd_snapshot; s->rto_total = c->diagnostic_rtos;
        s->ack_timing = l->ack_timing;
        s->rtt = l->data_rtt_us; s->jitter = l->data_jitter_us; s->rto = etcp_tx_rto_us(l);
        s->bw = l->bbr->bw_hi[0] > l->bbr->bw_hi[1] ? l->bbr->bw_hi[0] : l->bbr->bw_hi[1];
        if (s->bw > l->bbr->bw_lo) s->bw = l->bbr->bw_lo;
        s->ack_count = l->ack_q->count;
        s->ack_timer = !!c->ack_resp_timer; s->ack_till = !!c->ack_till_deadline_us; s->urgent_ack = l->ack_reply_pending;
        if (l->ack_q->head) s->ack_age_us = now - ((struct ACK_PACKET*)l->ack_q->head)->received_at_us;
        if (l->attempts->head && ((struct ETCP_TX_ATTEMPT*)l->attempts->head)->sent_at_us)
            s->attempt_age_us = now - ((struct ETCP_TX_ATTEMPT*)l->attempts->head)->sent_at_us;
        s->debt_us = diagnostic_debt(l); s->pacer_timer = !!l->shaper_timer; s->burst = l->burst_active;
        uint64_t tb = get_time_tb();
        s->pacer_ready_us = l->shaper_load_time_tb >= tb + SHAPER_BURST_DELAY_TB ?
            (l->shaper_load_time_tb - tb - SHAPER_BURST_DELAY_TB + 1) * 100 : 0;
        s->stalled = l->tx_stalled; s->rto_streak = l->data_rto_streak; s->app_bytes = ep[1-side].bytes;
        s->app_delta = ep[1-side].bytes - prior_app_bytes[side];
        s->fragment_head = c->input_queue->head ? c->input_queue->head->len : 0;
        s->send_head = c->input_send_q->head ? c->input_send_q->head->len : 0;
        s->forward_ref = l->forward_rx.ref_us; s->forward_delay = l->forward_rx.delay_us;
        s->rx_ref_generation = l->forward_rx.ref_generation;
        if (l->timestamp_rtt_us && l->timestamp_rtt_us >= started) {
            s->echo_us = l->timestamp_rtt_us - started;
            s->echo_rtt_us = (unsigned)l->rtt_last * 100;
            s->echo_tx_tb = (uint16_t)(l->rel_tt_last + (l->recv_dt_avg_tx >> 16));
        }
        s->forward_jitter = l->forward_rx.jitter_us; s->forward_marks = etcp_forward_marks(l, now);
        s->rx_drift = l->forward_rx.drift_us; s->rx_threshold = l->forward_rx.threshold_us; s->rx_clear = l->forward_rx.clear_us;
        s->rx_high = l->forward_rx.delay_high; s->rx_low = l->forward_rx.delay_low;
        s->safe_rate = l->bbr->udp.safe_rate; s->safe_cwnd = l->bbr->udp.safe_cwnd;
        s->paced_recovery = l->bbr->udp.paced_recovery;
        const struct bbr_delivery_filter* f = &l->bbr->delivery_filter;
        s->filtered_rate = f->rate; s->filter_window = f->window_us; s->filter_span = f->span_us;
        s->filter_spread = f->spread_us; s->filter_variation = f->variation_pm;
        s->filter_spread_samples = f->spread_count; s->filter_variation_samples = f->variation_count;
        struct etcp_rs_profile rs = etcp_rs_get_profile(l);
        s->rs_k = rs.k; s->rs_r = rs.r;
        s->settings = profiles[p]; s->channel_emulated = channels[p] != NULL;
        if (internet_reverse && side) { s->settings.kbps = internet_reverse; s->settings.loss_permille = reverse_loss; }
        s->bbr_phase = l->bbr->bootstrap_active ? "BOOTSTRAP" : bbr_diag_phase_name(bbr_diagnostic_phase(l->bbr));
        struct timeline_counts cur = timeline_counts(l), *old = &diagnostic_prior_counts[side][p];
        struct etcp_rs_diag diag = etcp_rs_get_diag(l);
        cur.pauses = diag.suspensions;
        cur.resumes = diag.resumed;
#ifdef ETCP_ADAPTIVE_TEST
        struct adaptive_path* u = l->adaptive;
        CHECK(u);
        s->recovering = !!u->stall_us;
        struct adaptive_wait w = u->wait; // Снимок не сдвигает границы измерений регулятора.
        adaptive_wait_update(&w, w.reason, now);
        cur.wait[0] = w.elapsed[WAIT_WINDOW]; cur.wait[1] = w.elapsed[WAIT_PACER];
        cur.wait[2] = w.elapsed[WAIT_IO]; cur.wait[3] = w.elapsed[WAIT_LIMIT];
        s->brake_pm = u->peak_brake_pm;
        s->predictions = u->predictions; s->matches = u->matches;
        u->peak_brake_pm = u->predictions = u->matches = 0;
        s->measured_tx = u->prior_tx; s->measured_rx = u->before; s->error_Bps = u->error_Bps;
#endif
        if (old->generation == cur.generation && old->epoch == cur.epoch) {
            for (unsigned i = 0; i < 4; i++) s->delta.wait[i] = cur.wait[i] - old->wait[i];
            s->delta.pauses = cur.pauses - old->pauses;
            s->delta.resumes = cur.resumes - old->resumes;
            s->delta.window = cur.window-old->window; s->delta.pacing = cur.pacing-old->pacing; s->delta.io = cur.io-old->io;
            s->delta.eligible = cur.eligible-old->eligible; s->delta.chosen = cur.chosen-old->chosen;
            s->delta.acked = cur.acked - old->acked; s->delta.data_rx = cur.data_rx - old->data_rx;
            s->delta.wire_tx = cur.wire_tx - old->wire_tx; s->delta.wire_rx = cur.wire_rx - old->wire_rx;
            s->delta.loss_rto = cur.loss_rto - old->loss_rto; s->delta.loss_gap = cur.loss_gap - old->loss_gap; s->delta.loss_rs = cur.loss_rs - old->loss_rs;
        }
        *old = cur;
        const struct dummynet_stats empty = {0};
        const struct dummynet_stats* ds = channels[p] ? dummynet_get_stats(channels[p], side) : &empty;
        struct dummynet_stats* previous = &diagnostic_previous[side][p];
        CHECK(ds->sent_bytes >= previous->sent_bytes && ds->recv_bytes >= previous->recv_bytes);
        // Независимая сверка по реальным датаграммам стенда (IPv4, даже короткие ACK длиннее 18 Б).
        CHECK(ds->sent_line_bytes == ds->sent_bytes + 66ULL*ds->sent);
        CHECK(ds->recv_line_bytes == ds->recv_bytes + 66ULL*ds->recv);
        CHECK(ds->serialized_line_bytes >= ds->sent_line_bytes);
        s->wire_bytes = ds->serialized_line_bytes - previous->serialized_line_bytes;
        s->channel_received = ds->recv_line_bytes - previous->recv_line_bytes;
        s->channel_lost = ds->lost - previous->lost; s->channel_dropped = ds->dropped - previous->dropped;
        s->channel_sent = ds->serialized_packets - previous->serialized_packets; s->queue_delay_sum = ds->queue_delay_sum_us - previous->queue_delay_sum_us;
        s->channel_pending = ds->queue_size; s->channel_peak = ds->queue_max; s->channel_delay_max_us = ds->max_queue_delay_us;
        *previous = *ds; s->stats = *d; memset(d, 0, sizeof(*d)); diagnostic_count++;
    }
    for (unsigned side = 0; side < 2; side++) prior_app_bytes[side] = ep[1-side].bytes;
    diagnostic_last_us = now;
}

/* Вывод после замера: dt_us обязателен для скоростей, особенно в коротком последнем срезе фазы. */
static void diagnostic_flush(void) {
    if (!diagnostic_file) return;
    diagnostic_flushing = 1;
    struct ETCP_ACK_TIMING previous_timing[2][PATHS] = {0};
    for (unsigned n = 0; n < diagnostic_count; n++) {
        const struct diagnostic_sample* s = &diagnostic_rows[n];
        const struct diagnostic_interval* d = &s->stats;
        CHECK(fprintf(diagnostic_file, "%s,%x,%s,%llu,%llu,%u,%u", case_name, enabled_mask, s->phase,
            (unsigned long long)s->time_us, (unsigned long long)s->interval_us, s->side, s->path) > 0);
        for (unsigned q = 0; q < 5; q++)
            CHECK(fprintf(diagnostic_file, ",%u,%llu", s->queue_count[q], (unsigned long long)s->queue_bytes[q]) > 0);
        CHECK(fprintf(diagnostic_file, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
            s->fresh, s->retries, s->normalizer_bytes, s->pending_bytes, s->normalizer_waiter, s->normalizer_flush,
            s->unacked, s->budget, s->flight, s->attempts, s->cwnd, s->pace, s->mode, s->cycle, s->min_rtt,
            s->rtt, s->jitter, s->rto, s->bw, s->ack_count, s->ack_timer) > 0);
        CHECK(fprintf(diagnostic_file, ",%u,%u,%llu,%llu,%lld,%u,%llu,%u,%u,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu",
            s->ack_till, s->urgent_ack, (unsigned long long)s->ack_age_us, (unsigned long long)s->attempt_age_us,
            (long long)s->debt_us, s->pacer_timer, (unsigned long long)s->pacer_ready_us, s->burst, s->stalled, s->rto_streak,
            s->channel_pending, s->channel_peak, (unsigned long long)s->channel_delay_max_us,
            (unsigned long long)s->wire_bytes, (unsigned long long)s->channel_received, (unsigned long long)s->channel_lost,
            (unsigned long long)s->channel_dropped, (unsigned long long)s->app_bytes) > 0);
        CHECK(fprintf(diagnostic_file, ",%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu",
            (unsigned long long)d->tx_data, (unsigned long long)d->fresh_rx, (unsigned long long)d->data_packets,
            (unsigned long long)d->retries, (unsigned long long)d->ack_only_packets, (unsigned long long)d->ack_only_wire,
            (unsigned long long)d->piggy_packets, (unsigned long long)d->piggy_bytes, (unsigned long long)d->ack_entries,
            (unsigned long long)d->ack_delay_sum, (unsigned long long)d->ack_delay_max, (unsigned long long)d->early_ack_entries,
            (unsigned long long)d->control_packets, (unsigned long long)d->samples, (unsigned long long)d->limited,
            (unsigned long long)d->app_limited, (unsigned long long)d->rtt_min, (unsigned long long)d->rtt_max) > 0);
        CHECK(fprintf(diagnostic_file, ",%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,%lld,%lld",
            (unsigned long long)d->ack_only_entries, (unsigned long long)d->ack_only_delay_sum,
            (unsigned long long)d->rtt_sum, (unsigned long long)d->rtt_samples,
            (unsigned long long)d->searches, (unsigned long long)d->window_blocked,
            (unsigned long long)d->pacer_blocked, (unsigned long long)d->observations, d->flight_min, d->flight_max,
            d->cwnd_min, d->cwnd_max, d->send_max, d->ack_max, (long long)d->debt_min_us, (long long)d->debt_max_us) > 0);
        CHECK(fprintf(diagnostic_file, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu", s->app_suspended, s->app_resume,
            s->fragment_suspended, s->fragment_resume, s->waiter_deferred, s->tx_state, s->tx_scheduled, s->tx_delayed,
            s->tx_running, s->active_attempts, s->next_seq, s->peer_till, s->local_till,
            (unsigned long long)d->ordinary_ack_packets, (unsigned long long)d->early_ack_packets) > 0);
        CHECK(fprintf(diagnostic_file, ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu,%llu,%llu",
            s->bbr_bw_hi[0], s->bbr_bw_hi[1], s->bbr_bw_lo, s->bbr_inflight_hi, s->bbr_inflight_lo,
            s->bbr_ack_extra[0], s->bbr_ack_extra[1], s->bbr_ack_phase, s->bbr_window.input, s->bbr_window.target,
            s->bbr_window.after_target, s->bbr_window.model_cap, s->bbr_window.output,
            (unsigned long long)s->rto_total, (unsigned long long)d->bbr_lost_bytes,
            (unsigned long long)d->target_cuts, (unsigned long long)d->model_cuts) > 0);
        const struct ETCP_ACK_TIMING* timing = &s->ack_timing;
        CHECK(fprintf(diagnostic_file, ",%llu,%llu,%llu,%llu,%llu,%lld,%lld",
            (unsigned long long)timing->attempt_id, (unsigned long long)timing->local_send_us,
            (unsigned long long)timing->peer_receive_us, (unsigned long long)timing->peer_ack_us,
            (unsigned long long)timing->local_ack_us, (long long)timing->forward_clock_us, (long long)timing->backward_clock_us) > 0);
        struct ETCP_ACK_TREND trend;
        etcp_ack_timing_trend(&previous_timing[s->side][s->path],timing,2000000,ETCP_ACK_CLOCK_DRIFT_PPM,&trend);
        previous_timing[s->side][s->path] = *timing;
        CHECK(fprintf(diagnostic_file, ",%u,%u,%lld,%lld", trend.interval_us, trend.clock_error_us,
            (long long)trend.forward_delta_us, (long long)trend.backward_delta_us) > 0);
        CHECK(fprintf(diagnostic_file, ",%u,%u,%s,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu",
            diagnostic_trial, failures - diagnostic_initial_failures + diagnostic_fatal, s->bbr_phase, s->settings.rtt_ms, s->settings.kbps,
            s->settings.random_ms, fast_loss_active && fast_loss_delay_us ? fast_loss_permille : s->settings.loss_permille, s->channel_emulated,
            trial_seed, fast_loss_disabled, gap_repeats_disabled, (unsigned long long)s->delta.acked,
            (unsigned long long)s->delta.data_rx, (unsigned long long)s->delta.wire_tx, (unsigned long long)s->delta.wire_rx,
            (unsigned long long)s->delta.loss_rto, (unsigned long long)s->delta.loss_gap, (unsigned long long)s->delta.loss_rs) > 0);
        CHECK(d->plain_bytes >= d->tx_data + d->rs_parity + d->filler + d->ack_bytes);
        CHECK(fprintf(diagnostic_file, ",%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu",
            s->fragment_head, s->send_head, s->forward_ref, s->forward_delay, s->forward_jitter, s->forward_marks, s->safe_rate,
            s->safe_cwnd, (unsigned long long)s->app_delta, (unsigned long long)s->channel_sent, (unsigned long long)s->queue_delay_sum,
            (unsigned long long)d->plain_bytes, (unsigned long long)d->ack_bytes, (unsigned long long)d->rs_parity,
            (unsigned long long)d->filler, (unsigned long long)d->retry_bytes, (unsigned long long)d->first_sends,
            (unsigned long long)d->admission_us, (unsigned long long)d->ready_us, (unsigned long long)d->admission_max,
            (unsigned long long)d->ready_max, (unsigned long long)s->delta.window, (unsigned long long)s->delta.pacing,
            (unsigned long long)s->delta.io, (unsigned long long)s->delta.eligible, (unsigned long long)s->delta.chosen,
            (unsigned long long)(d->plain_bytes-d->tx_data-d->rs_parity-d->filler-d->ack_bytes)) > 0);
        CHECK(fprintf(diagnostic_file, ",%u,%u,%llu,%u,%u,%llu,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%u", s->rx_threshold, s->rx_clear,
            (unsigned long long)s->rx_drift, s->rx_high, s->rx_low, (unsigned long long)d->input_packets, (unsigned long long)d->input_sum_us,
            s->rs_k, s->rs_r, s->paced_recovery, s->filtered_rate, s->filter_window, s->filter_span, s->filter_spread, s->filter_variation,
            s->filter_spread_samples, s->filter_variation_samples, (unsigned long long)d->parity_rx,
            d->rate_wait) > 0);
        CHECK(fprintf(diagnostic_file, ",%llu,%u,%u,%u,%u,%u,%u", (unsigned long long)s->echo_us, s->echo_rtt_us, s->echo_tx_tb,
            d->rs_repairs, d->rs_first, d->rs_active, s->rx_ref_generation) > 0);
        CHECK(d->repeat_piggy <= d->piggy_bytes && d->repeat_bytes <= d->piggy_bytes + d->ack_only_wire + d->other_ack_bytes);
        CHECK(fprintf(diagnostic_file, ",%llu,%llu,%llu,%llu", (unsigned long long)d->repeat_bytes,
            (unsigned long long)d->repeat_piggy, (unsigned long long)d->repeat_retired, (unsigned long long)d->other_ack_bytes) > 0);
        CHECK(fprintf(diagnostic_file, ",%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,%u\n",
            (unsigned long long)d->retry_line, (unsigned long long)d->parity_line,
            (unsigned long long)s->delta.wait[0], (unsigned long long)s->delta.wait[1],
            (unsigned long long)s->delta.wait[2], (unsigned long long)s->delta.wait[3],
            s->measured_tx, s->measured_rx, s->error_Bps, (unsigned long long)s->delta.pauses, (unsigned long long)s->delta.resumes,
            (unsigned long long)d->line_starts, (unsigned long long)d->line_wait_us, (unsigned long long)d->line_peak_us,
            s->brake_pm, s->predictions, s->matches, d->data_min_line, d->data_max_line, d->short_data, s->recovering) > 0);
        DEBUG_DEBUG(DEBUG_CATEGORY_DEBUG, "MPATH %s mask=%x %s t_ms=%llu dt_us=%llu side=%u path=%u "
            "Q_app=%u Q_fragment=%u Q_send=%u(new=%u retry=%u) Q_ACK=%u age_us=%llu flight=%u/%u "
            "pace_Bps=%u debt_us=%lld ready_us=%llu timer=%u window_blocked_checks=%llu pacer_blocked_checks=%llu "
            "channel_pending=%u mode=%u/%u DATA_B=%llu ACKonly=%llu early_ACK_entries=%llu early_ACK_packets=%llu "
            "BW_q16=%u/%u/%u inflight_hi_lo=%u/%u target=%u model_cap=%u "
            "window_steps=%u/%u/%u cuts=%llu/%llu BBR_lost_B=%llu RTO_total=%llu",
            case_name, enabled_mask, s->phase, (unsigned long long)(s->time_us/1000), (unsigned long long)s->interval_us,
            s->side, s->path, s->queue_count[0], s->queue_count[1], s->queue_count[2], s->fresh, s->retries,
            s->ack_count, (unsigned long long)s->ack_age_us, s->flight, s->cwnd, s->pace, (long long)s->debt_us,
            (unsigned long long)s->pacer_ready_us, s->pacer_timer,
            (unsigned long long)d->window_blocked, (unsigned long long)d->pacer_blocked,
            s->channel_pending, s->mode, s->cycle, (unsigned long long)d->tx_data,
            (unsigned long long)d->ack_only_packets, (unsigned long long)d->early_ack_entries, (unsigned long long)d->early_ack_packets,
            s->bbr_bw_hi[0], s->bbr_bw_hi[1], s->bbr_bw_lo, s->bbr_inflight_hi, s->bbr_inflight_lo,
            s->bbr_window.target, s->bbr_window.model_cap,
            s->bbr_window.input, s->bbr_window.after_target, s->bbr_window.output,
            (unsigned long long)d->target_cuts, (unsigned long long)d->model_cuts,
            (unsigned long long)d->bbr_lost_bytes, (unsigned long long)s->rto_total);
    }
    CHECK(fflush(diagnostic_file) == 0);
    if (checks_file) CHECK(fflush(checks_file) == 0);
    if (events_file) CHECK(fflush(events_file) == 0);
    u_free(diagnostic_rows); diagnostic_rows = NULL; diagnostic_capacity = diagnostic_count = 0; diagnostic_flushing = 0;
}

/* Выборочная диагностика модели: один sample на линк/100мс, без packet-level спама всего ETCP. */
/* Точная привязка первых пар к пакету шейпера. Сверяем датаграмму до расшифровки, в файл попадают только времена и размер. */
struct release_sample {
    uint64_t planned_us, sent_us;
    size_t size;
    uint8_t bytes[DUMMYNET_MAX_PKT_SIZE];
};
static struct release_sample releases[2][PATHS][32];
static unsigned release_pos[2][PATHS];

static void record_release(struct dummynet* dn, int dir, uint64_t planned_us, uint64_t sent_us, const void* data, size_t size) {
    if (!diagnostic_active || sent_us > started + 1000000) return;
    unsigned path = 0;
    while (path < path_count && channels[path] != dn) path++;
    CHECK(path < path_count && size <= DUMMYNET_MAX_PKT_SIZE);
    struct release_sample* p = &releases[dir][path][release_pos[dir][path]++ % 32];
    p->planned_us = planned_us; p->sent_us = sent_us; p->size = size;
    memcpy(p->bytes, data, size);
}

void __real_etcp_link_io_receive(struct ETCP_LINK*, struct ll_entry*);
void __wrap_etcp_link_io_receive(struct ETCP_LINK* link, struct ll_entry* entry) {
    if (flow_file && diagnostic_active && get_time_us() <= started + 1000000) {
        unsigned side = link->etcp->instance == ep[1].inst;
        struct diagnostic_interval* d = diagnostic_for(link);
        uint64_t read_us;
        CHECK(d && entry->size >= sizeof(read_us));
        memcpy(&read_us, entry->data, sizeof(read_us));
        unsigned path = (unsigned)(d - diagnostic_stats[side]);
        for (unsigned i = 0; i < 32; i++) {
            struct release_sample* p = &releases[1-side][path][i];
            if (!p->size || p->size != entry->len || memcmp(p->bytes, entry->dgram, p->size)) continue;
            CHECK(fprintf(flow_file, "%u,%u,%u,read,%llu,0,0,%zu,%llu,%llu,0,0,0,0,0,0,0,0\n", diagnostic_trial, 1-side, path,
                (unsigned long long)read_us, p->size, (unsigned long long)p->planned_us, (unsigned long long)p->sent_us) > 0);
            p->size = 0; break;
        }
    }
    __real_etcp_link_io_receive(link, entry);
}

// Только internet с одним прямым путём. Модели меняют допуск отчёта, решения принимают штатные BBR и STREAM.
static struct {
    const char* mode;
    unsigned tx, rx, initial_us, windows, injected, noisy, refreshed, confirmed, rejected;
    int64_t delta;
} noise;

// В начале каждой очереди можно воспроизвести застывший шум. Задержку, QUEUE и скорость измеряет сам ETCP.
static void noise_window(struct ETCP_FORWARD_RX* rx, uint32_t previous) {
    if (!(rx->flags & BBR_FWD_QUEUE)) { noise.windows = 0; return; }
    uint32_t scale = bbr_forward_queue_scale_us(rx->ref_us, rx->multiple_data);
    struct bbr_forward_thresholds limit = bbr_forward_thresholds(rx->ref_us, scale, rx->jitter_us);
    if (!noise.windows && noise.initial_us > rx->jitter_us) {
        rx->jitter_us = noise.initial_us;
        if (rx->jitter_us > limit.jitter_limit_us) rx->flags |= BBR_FWD_NOISY;
        noise.injected++;
    }
    int64_t delta = (int64_t)rx->delay_us - previous;
    noise.windows++;
    noise.noisy += !!(rx->flags & BBR_FWD_NOISY);
    // Вторая разность убирает линейный рост очереди. Ждём три минимума одного эпизода.
    if (noise.rx && noise.windows >= 3 && rx->jitter_us > limit.jitter_limit_us) {
        uint64_t residual = llabs(delta - noise.delta) / 2;
        rx->jitter_us = (7ULL * rx->jitter_us + residual + 7) / 8;
        if (rx->jitter_us <= limit.jitter_limit_us && rx->drift_us <= limit.clear_us) {
            rx->flags &= ~BBR_FWD_NOISY;
            noise.refreshed++;
        }
        DEBUG_TRACE(DEBUG_CATEGORY_DEBUG, "Noise RX extra_us=%u residual_us=%llu jitter_us=%u limit_us=%u flags=%u",
            rx->delay_us, (unsigned long long)residual, rx->jitter_us, limit.jitter_limit_us, rx->flags);
    }
    noise.delta = delta;
}

// RX включает parity, flight содержит только DATA. Для опыта требуем хотя бы половину объёма за base + extra.
static int noise_confirm(const struct bbr_rate_sample* s, uint32_t base, uint32_t flight) {
    const struct bbr_forward_sample* q = &s->forward;
    unsigned mask = BBR_FWD_VALID | BBR_FWD_QUEUE | BBR_FWD_NOISY;
    if (!s->forward_sent_tb || !q->multiple_data || (q->marks & (mask | BBR_FWD_DRAINED)) != mask) return 0;
    int ok = bbr_forward_ref_us(base) && s->forward_rate && s->rtt_us != UINT32_MAX &&
        s->rtt_us >= (uint64_t)base + q->delay_us / 2 && 2000000ULL * flight >= (uint64_t)s->forward_rate * (base + (uint64_t)q->delay_us);
    noise.confirmed += ok;
    noise.rejected += !ok;
    DEBUG_TRACE(DEBUG_CATEGORY_DEBUG, "Noise TX base_us=%u extra_us=%u rtt_us=%u RX_Bps=%u flight_B=%u confirmed=%d",
        base, q->delay_us, s->rtt_us, s->forward_rate, flight, ok);
    return ok;
}

// Закрытое окно не включает DATA, вызвавший его закрытие. При повторном QUEUE сохраняем оба исходных окна.
void __real_etcp_forward_data(struct ETCP_LINK*, uint64_t, uint16_t, uint64_t);
void __wrap_etcp_forward_data(struct ETCP_LINK* link, uint64_t serial, uint16_t stamp, uint64_t now) {
    static uint64_t first[2][PATHS];
    struct ETCP_FORWARD_RX* rx = &link->forward_rx;
    uint64_t last = rx->serial, flags_us = rx->flags_us;
    uint32_t previous = rx->delay_us;
    __real_etcp_forward_data(link, serial, stamp, now);
    if (noise.mode && measuring && rx->flags_us && rx->flags_us != flags_us && link->etcp->instance == ep[1].inst)
        noise_window(rx, previous);
    if (!flow_file || !diagnostic_active || rx->serial != serial || last == serial) return;
    unsigned side = link->etcp->instance == ep[1].inst;
    struct diagnostic_interval* d = diagnostic_for(link);
    CHECK(d);
    unsigned path = (unsigned)(d - diagnostic_stats[side]);
    if (rx->flags_us && rx->flags_us != flags_us)
        CHECK(fprintf(flow_file, "%u,%u,%u,window,%llu,%llu,%llu,0,0,0,%u,%u,0,0,0,0,0,0\n", diagnostic_trial, 1-side, path,
            (unsigned long long)rx->flags_us, (unsigned long long)first[side][path], (unsigned long long)last, rx->flags, rx->delay_high) > 0);
    if (rx->samples == 1) first[side][path] = serial;
}

void __real_bbr_main(struct bbr*, const struct bbr_rate_sample*, uint32_t*, uint32_t*, uint32_t, uint32_t, int);

// Одна проба на первом решении STARTUP → DOWN. В контроле те же окна ACK без ограничения темпа.
static struct {
    int enabled, reduce, done;
    void* timer;
    uint64_t start_tb, until_tb, timeout_tb, sent;
    uint32_t period_us, peak_us, low_us, noise_us, prior_us, cap, restore;
} slowdown;

static uint64_t slowdown_sent(void) {
    const struct etcp_rs_traffic* sent = &ep[0].conn->rs_traffic;
    return sent->fresh + sent->retry + sent->parity;
}

// Снять временный предел даже при молчании ACK. Окно и рабочую ставку считает обычный BBR.
static void slowdown_release(void* arg) {
    (void)arg;
    struct ETCP_LINK* link = ep[0].conn->links;
    slowdown.timer = NULL;
    slowdown.until_tb = get_time_tb();
    if (slowdown.restore) {
        link->bbr_model_pacing = slowdown.restore;
        etcp_loadbalancer_set_pacing_rate(link, slowdown.restore);
        slowdown.restore = 0;
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet slowdown release duration_us=%llu sent_B=%llu",
        (unsigned long long)((slowdown.until_tb - slowdown.start_tb) * 100), (unsigned long long)(slowdown_sent() - slowdown.sent));
}

static void slowdown_ack(struct bbr* model, const struct bbr_rate_sample* s, uint32_t cwnd, uint32_t* pacing,
                         uint32_t mss, uint32_t flight, int limited) {
    const struct bbr_forward_sample* q = &s->forward;
    uint64_t now = get_time_tb();
    if (!slowdown.start_tb) {
        if (model->mode != BBR_STARTUP || !model->startup_queue_us || q->delay_us <= model->min_rtt_us) return;
        // Проверяем решение на копии, чтобы не дублировать условия выхода и не менять рабочую ставку до пробы.
        struct bbr trial = *model;
        uint32_t pace = *pacing;
        trial.on_cwnd_update = NULL;
        __real_bbr_main(&trial, s, &cwnd, &pace, mss, flight, limited);
        if (trial.diag_reason != BBR_DIAG_FORWARD_QUEUE || !trial.udp.draining) return;
        slowdown.start_tb = now;
        slowdown.sent = slowdown_sent();
        slowdown.timer = uasync_set_timeout(ua, model->min_rtt_us / 100, NULL, slowdown_release, "startup_slowdown");
        CHECK(slowdown.timer);
        slowdown.timeout_tb = now + 3ULL * s->data_to_ack_us / 100;
        slowdown.cap = (uint32_t)(s->forward_rate * 6ULL / 10);
        if (slowdown.cap < BBR_UDP_MIN_BYTES_PER_SEC) slowdown.cap = BBR_UDP_MIN_BYTES_PER_SEC;
        slowdown.period_us = bbr_forward_period_us(model->min_rtt_us);
        slowdown.peak_us = q->delay_us;
        slowdown.noise_us = q->jitter_us;
        slowdown.low_us = UINT32_MAX;
        slowdown.prior_us = model->startup_queue_us;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet slowdown begin t_us=%llu base_us=%u extra_us=%u jitter_us=%u RX_Bps=%u cap_Bps=%u",
            (unsigned long long)(now * 100 - started), model->min_rtt_us, q->delay_us, q->jitter_us, s->forward_rate,
            slowdown.reduce ? slowdown.cap : 0);
    }
    if (slowdown.restore) *pacing = slowdown.restore;
    slowdown.restore = 0;
    if (!flight || model->mode != BBR_STARTUP || (q->marks & BBR_FWD_DRAINED)) slowdown.prior_us = 0;
    // ACK старых DATA ещё могут видеть рост. Для отклика ждём DATA, отправленные после целого RTT пробы.
    int fresh = s->forward_sent_tb && q->multiple_data && (q->marks & BBR_FWD_VALID) && !(q->marks & BBR_FWD_NOISY);
    if (fresh && s->forward_sent_tb < slowdown.start_tb && q->delay_us > slowdown.peak_us) slowdown.peak_us = q->delay_us;
    if (slowdown.timer) { model->startup_queue_us = 0; return; }
    if (fresh && now <= slowdown.timeout_tb && s->forward_sent_tb >= slowdown.until_tb && q->delay_us < slowdown.low_us)
        slowdown.low_us = q->delay_us;
    if (now >= slowdown.timeout_tb || (fresh && s->forward_sent_tb >= slowdown.until_tb + 2 * slowdown.period_us / 100)) {
        int valid = slowdown.low_us != UINT32_MAX;
        uint32_t drop = slowdown.low_us < slowdown.peak_us ? slowdown.peak_us - slowdown.low_us : 0;
        int lower = valid && drop >= 12000 + 2 * slowdown.noise_us;
        if (!valid) DEBUG_WARN(DEBUG_CATEGORY_DEBUG, "Internet slowdown expired without fresh feedback");
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet slowdown end elapsed_us=%llu valid=%d peak_us=%u low_us=%u drop_us=%u lower=%d startup=%u",
            (unsigned long long)((now - slowdown.start_tb) * 100), valid, slowdown.peak_us, valid ? slowdown.low_us : 0,
            drop, lower, model->mode == BBR_STARTUP);
        slowdown.done = 1;
        // При снижении сохраняем начало серии. Для выхода всё ещё нужна очередь на границе раунда.
        if (lower) model->startup_queue_us = slowdown.prior_us;
    } else model->startup_queue_us = 0;
}

#ifdef ETCP_ADAPTIVE_TEST
static FILE* rounds_file;

// Привязка к срезам data.csv по time_us. Границы и прогноз берём до решения, новый темп и срок после него.
static void diagnostic_round(unsigned side, unsigned path, const struct ETCP_LINK* link, const struct adaptive_group* g,
                             const struct adaptive_decision* a, const char* action, uint32_t base_us, uint32_t safe, uint32_t tested) {
    static const char* const fits[] = {"unknown", "free", "match", "below", "above"};
    const struct adaptive_path* u = link->adaptive;
    const struct bbr_udp_probe* p = &link->bbr->udp;
    const struct adaptive_round* r = &a->round;
    const struct adaptive_measurement* m = &a->sample;
    uint64_t tx_bytes = g->tx.paid > r->tx_begin.paid && r->tx_begin.serial ? g->tx.paid - r->tx_begin.paid : 0;
    CHECK(fprintf(rounds_file, "%" PRIu64 ",%u,%u,%s,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u,%d,%u,%u,%u,%u,%u,%u,%u,%u,"
        "%d,%" PRId64 ",%" PRId64 ",%d,%d,%d,%d,%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%s,%d,%d,%d,%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%u,%u,%u",
        u->progress_us - started, side, path, bbr_diag_phase_name(a->phase), action, a->started_tb, a->deadline_tb,
        r->tx_begin.serial, g->tx.serial, u->progress_us - r->last_us, tx_bytes, r->last.bytes - r->first.bytes, m->paired_bytes,
        m->tx_us, m->rx_us, m->window_us, r->intervals, m->busy, a->base, a->requested, a->prior_tx, a->prior_rx, m->tx, m->rx,
        u->error_Bps, r->queue_us, a->trend, a->forward_us, a->backward_us, a->reverse, a->rising, a->overload, a->clean,
        r->brake_pm, r->noise_us, r->hypothesis_Bps, a->prediction.expected_us, a->prediction.observed_us, fits[a->prediction.fit],
        a->forecast, a->at_limit, u->at_limit, p->safe_rate, link->bbr_model_pacing, u->next.step_pm, p->deadline_tb, p->next_tb,
        r->weight_pm, u->variation.count, u->variation.changes, u->variation.large,
        r->fit.count, r->fit.sigma_us, r->fit.margin_us, r->fit.rise_us) > 0);
    const struct adaptive_tail* t = &u->tail;
    CHECK(fprintf(rounds_file, ",%" PRIu64 ",%" PRIu64 ",%u,%" PRIu64 ",%u,%u,%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%d,%u,%u,%u,%u,%u,%u,%u,%u\n",
        t->round.tx_begin.serial, t->through, t->round.intervals, t->sample.paired_bytes, t->sample.tx, t->sample.rx,
        t->sample.tx_us, t->sample.rx_us, t->round.fit.rise_us, t->round.fit.margin_us, t->ceiling_Bps, t->confirmed,
        base_us, p->baseline_us, u->window_rtt_us, safe, tested, p->safe_cwnd, link->inflight_lim_bytes, link->inflight_bytes) > 0);
}

// Состояние пути не должно пережить смену объекта или сброс транспортной эпохи.
#endif

// Событие фиксируется в момент решения, в том числе при завершении целой группы ACK.
static void record_flow_change(struct ETCP_LINK* link, unsigned side, unsigned path, const struct bbr_rate_sample* sample,
                               unsigned boot, uint64_t probe, uint64_t drain) {
    const struct ETCP_ACK_TIMING* t = &link->ack_timing;
    CHECK(fprintf(flow_file, "%u,%u,%u,%s,%llu,0,0,%u,0,0,%u,0,%llu,%llu,%llu,%llu,%u,0\n",
        diagnostic_trial, side, path, boot ? "seed" : "down", (unsigned long long)get_time_us(), sample->acked_bytes, sample->forward.marks,
        (unsigned long long)t->peer_ack_us, (unsigned long long)t->peer_receive_us, (unsigned long long)(probe * 100),
        (unsigned long long)(drain * 100), sample->bootstrap_rate) > 0);
}

static void diagnostic_attempt(const struct ETCP_LINK* measured, unsigned side, unsigned path, const struct bbr_rate_sample* sample) {
    const struct bbr* model = measured->bbr;
    const struct ETCP_ACK_TIMING* t = &measured->ack_timing;
    // Служебный DATA из setup мог получить ACK уже в измеряемом интервале.
    if (attempts_file && t->local_send_us >= started && t->attempt_id && t->attempt_id != last_timing[side][path]) {
        last_timing[side][path] = t->attempt_id;
        CHECK(fprintf(attempts_file, "%u,%s,%u,%u,ack,%llu,%llu,%u,%llu,%llu,%llu,%u,%u,%u,%u,%u,0,0,0\n",
            diagnostic_trial, case_name, side, path, (unsigned long long)t->local_send_us, (unsigned long long)t->attempt_id,
            sample->acked_bytes, (unsigned long long)t->peer_receive_us, (unsigned long long)t->peer_ack_us,
            (unsigned long long)t->local_ack_us, sample->rtt_us, sample->forward.marks, model->min_rtt_us,
            model->udp.safe_rate, bbr_diagnostic_phase(model)) > 0);
    }
}

static void diagnostic_sample(struct diagnostic_interval* d, const struct bbr* model, const struct bbr_rate_sample* sample, int limited) {
    d->samples++; d->limited += !!limited; d->app_limited += !!sample->is_app_limited;
    d->bbr_lost_bytes += sample->lost > 0 ? (unsigned)sample->lost : 0;
    d->target_cuts += model->cwnd_snapshot.after_target < model->cwnd_snapshot.input;
    d->model_cuts += model->cwnd_snapshot.output < model->cwnd_snapshot.after_target;
    if (sample->rtt_us) {
        if (!d->rtt_min || sample->rtt_us < d->rtt_min) d->rtt_min = sample->rtt_us;
        if (sample->rtt_us > d->rtt_max) d->rtt_max = sample->rtt_us;
        d->rtt_sum += sample->rtt_us; d->rtt_samples++;
    }
}

#ifdef ETCP_ADAPTIVE_TEST
// Только наблюдение. И на стенде, и в приложении точки и решения формирует libutun.
void __real_adaptive_collect(struct adaptive_group*, struct adaptive_path*, const struct ETCP_LINK*, const struct bbr_rate_sample*, int);
void __wrap_adaptive_collect(struct adaptive_group* g, struct adaptive_path* u, const struct ETCP_LINK* link,
                             const struct bbr_rate_sample* sample, int limited) {
    uint32_t prev = g->acked;
    __real_adaptive_collect(g, u, link, sample, limited);
    struct diagnostic_interval* d = diagnostic_for(link);
    if (!d) return;
    unsigned side = link->etcp == ep[1].conn, path = d - diagnostic_stats[side];
    if (path_test.active && !side && path_test.restored && !path_test.first_ack[path] &&
        link->ack_timing.local_send_us >= path_test.restored && !link->path_check.since_us && !link->tx_stalled)
        path_test.first_ack[path] = get_time_us();
    diagnostic_attempt(link, side, path, sample);
    diagnostic_sample(d, link->bbr, sample, limited);
    if (recovery_log.detail && !side && u->stall_us) {
        const struct ETCP_ACK_TIMING* t = &link->ack_timing;
        // Метки на разных часах. Интервалы считаем на каждой стороне отдельно.
        recovery_event("open-data", t->attempt_id, t->local_send_us, t->peer_receive_us);
        const struct adaptive_original* a = &u->history[(t->attempt_id >> 16) % ADAPTIVE_TX_HISTORY];
        if (t->attempt_id && a->id == t->attempt_id)
            recovery_event("open-tx", a->tx.serial, a->tx.paid - a->tx.line_bytes, a->tx.line_bytes);
        recovery_event("open-rate", sample->acked_line, u->spacing.pair_Bps, g->burst_Bps);
        recovery_event("open-rtt", sample->rtt_us, link->bbr->udp.baseline_us, u->jitter_us);
    }
    if (recovery_log.file && !side && g->acked != prev) recovery_log.sample = link->ack_timing.attempt_id;
}

uint64_t __real_adaptive_answer(struct adaptive_path*, struct ETCP_LINK*, const struct adaptive_group*, int);
uint64_t __wrap_adaptive_answer(struct adaptive_path* u, struct ETCP_LINK* link, const struct adaptive_group* g, int progress) {
    int capture = recovery_log.file && link->etcp == ep[0].conn;
    if (capture && recovery_log.ack) {
        if (recovery_log.sample) recovery_event("sample", recovery_log.sample, link->tx_link_serial, 0);
        recovery_event("feedback", link->etcp->rx_ack_till, link->tx_link_serial, link->etcp->ack_packets_count);
        if (recovery_log.detail && u->stall_us)
            recovery_event("evidence", g->highest, g->count, progress);
        recovery_log.ack = 0;
    }
    int was_probe = u->till_probe;
    unsigned before = link->bbr_model_cwnd;
    uint64_t due = __real_adaptive_answer(u, link, g, progress);
    if (!was_probe && u->till_probe && diagnostic_for(link))
        diagnostic_decision(link, "recovery", "till-probe", "CRUISE", "CRUISE", NULL, before, link->bbr_model_cwnd, get_time_us());
    if (capture && due) recovery_event("earlier", link->etcp->rx_ack_till + 1, u->order.missing, due-started);
    return due;
}

const char* __real_adaptive_ack(struct adaptive_path*, struct ETCP_LINK*, const struct adaptive_group*, struct adaptive_decision*);
const char* __wrap_adaptive_ack(struct adaptive_path* u, struct ETCP_LINK* link, const struct adaptive_group* g, struct adaptive_decision* a) {
    struct bbr* b = link->bbr;
    uint64_t seq = b->diag_seq, probe = b->udp.deadline_tb ? b->udp.started_tb : 0, drain = b->udp.drain_tb;
    unsigned draining = b->udp.draining;
    uint64_t stall = u->stall_us;
    uint32_t prior = b->udp.safe_rate;
    uint32_t previous = link->bbr_model_cwnd;
    uint32_t baseline = b->udp.baseline_us, safe = b->udp.safe_cwnd, tested = probe && !draining ? b->udp.step_cwnd : 0;
    const char* action = __real_adaptive_ack(u, link, g, a);
    // Проверяем событие, даже если следующий ACK успеет уменьшить окно до периодического среза.
    if (action && !strcmp(action, "window-accepted") &&
        (b->udp.safe_cwnd > tested || link->inflight_lim_bytes > tested || b->udp.baseline_us > baseline)) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "Window probe exceeded proof link=%u tested=%u safe=%u applied=%u base_us=%u->%u",
            link->local_link_id, tested, b->udp.safe_cwnd, link->inflight_lim_bytes, baseline, b->udp.baseline_us);
        CHECK(0);
    }
    if (action && (!strcmp(action, "window-rejected") || !strcmp(action, "no-demand")) && b->udp.safe_cwnd > safe) {
        DEBUG_ERROR(DEBUG_CATEGORY_GENERAL, "Window grew on %s link=%u safe=%u->%u tested=%u base_us=%u->%u",
            action, link->local_link_id, safe, b->udp.safe_cwnd, tested, baseline, b->udp.baseline_us);
        CHECK(0);
    }
    if (recovery_log.detail && stall && link->etcp == ep[0].conn) {
        if (g->burst_Bps) recovery_event("burst-rate", prior, g->burst_Bps, !u->stall_us && g->acked ? b->udp.safe_rate : 0);
        recovery_event("fresh", g->acked, g->max_rtt_us, (uint64_t)b->udp.baseline_us + adaptive_recovery_margin_us(u));
        recovery_event("recovery-rtt", g->recovery_bytes, g->recovery_rtt_us, (uint64_t)b->udp.baseline_us + adaptive_recovery_margin_us(u));
        recovery_event("window", g->delivered, u->recovered_bytes, link->inflight_lim_bytes);
    }
    // Непрерывная проба может подтвердить несколько повышений без выхода из фазы PROBE.
    if (b == cruise_events.model && action && a->phase == BBR_DIAG_CRUISE_PROBE && b->udp.safe_rate > a->base)
        cruise_events.accepted++;
    struct diagnostic_interval* d = diagnostic_for(link);
    if (!d) return action;
    unsigned side = link->etcp == ep[1].conn, path = d - diagnostic_stats[side];
    if (action) diagnostic_round(side, path, link, g, a, action, baseline, safe, tested);
    if (stall && !u->stall_us && u->till_probe && !(g->acked && g->burst_Bps) && u->recovered_bytes >= 3*link->etcp->normalizer->frag_size) {
        // У группы может быть точный RTT, хотя точка RX уже не продвигается.
        struct bbr_rate_sample confirmed = {.acked_bytes=g->recovery_bytes, .rtt_us=g->recovery_rtt_us};
        diagnostic_decision(link, "recovery", "rtt-confirmed", "CRUISE", "CRUISE",
            &confirmed, previous, link->bbr_model_cwnd, get_time_us());
    } else if (stall && (!u->stall_us || (previous == link->etcp->normalizer->frag_size && previous != link->bbr_model_cwnd)))
        diagnostic_decision(link, "recovery", u->stall_us ? "first-response" : "delivery-confirmed", "CRUISE", "CRUISE",
            &g->end, previous, link->bbr_model_cwnd, get_time_us());
    if (stall && adaptive_waiting(u, link) && previous > link->etcp->normalizer->frag_size &&
        previous < b->udp.safe_cwnd && link->bbr_model_cwnd == b->udp.safe_cwnd && u->prior_bytes >= 3*link->etcp->normalizer->frag_size)
        diagnostic_decision(link, "recovery", "prior-window", "CRUISE", "CRUISE", NULL, previous, link->bbr_model_cwnd, get_time_us());
    if (flow_file && !draining && b->udp.draining) record_flow_change(link, side, path, &g->end, 0, probe, drain);
    diagnostic_bbr_events(link, side, path, seq, &g->end);
    return action;
}

int __real_adaptive_stall(struct adaptive_path*, struct ETCP_LINK*);
int __wrap_adaptive_stall(struct adaptive_path* u, struct ETCP_LINK* link) {
    uint32_t before = link->bbr_model_cwnd;
    unsigned phase = bbr_diagnostic_phase(link->bbr);
    int stalled = __real_adaptive_stall(u, link);
    struct diagnostic_interval* d = stalled ? diagnostic_for(link) : NULL;
    if (d) {
        unsigned side = link->etcp == ep[1].conn, path = d - diagnostic_stats[side];
        diagnostic_bbr_events(link, side, path, UINT64_MAX, NULL);
        diagnostic_decision(link, "recovery", "no-progress", bbr_diag_phase_name(phase), "CRUISE",
            NULL, before, link->bbr_model_cwnd, get_time_us());
    }
    return stalled;
}
#endif

void __wrap_bbr_main(struct bbr* model, const struct bbr_rate_sample* sample, uint32_t* cwnd, uint32_t* pacing,
                     uint32_t mss, uint32_t inflight, int limited) {
    if (wifi_jitter_budget) for (unsigned side = 0; side < 2; side++) if (ep[side].conn)
        for (struct ETCP_LINK* l = ep[side].conn->links; l; l = l->next) if (l->bbr == model) {
            uint64_t budget = BBR_STARTUP_QUEUE_BUDGET_US + 2ULL * l->data_jitter_us;
            model->startup_queue_budget_us = budget > UINT32_MAX ? UINT32_MAX : (uint32_t)budget;
        }
    unsigned boot = model->bootstrap_active, paced = model->udp.paced_recovery, old_cwnd = *cwnd;
    uint64_t event_start = model->diag_seq;
    struct ETCP_LINK* measured = NULL;
    struct diagnostic_interval* d = NULL;
    unsigned side = 0, path = 0;
    for (unsigned i = 0; diagnostic_active && !measured && i < 2; i++)
        for (struct ETCP_LINK* l = ep[i].conn->links; l; l = l->next) if (l->bbr == model) {
            measured = l; side = i; d = diagnostic_for(l); break;
        }
    if (d) {
        path = (unsigned)(d - diagnostic_stats[side]);
        diagnostic_bbr_events(measured, side, path, event_start, NULL);
        diagnostic_attempt(measured, side, path, sample);
    }
    struct bbr_rate_sample confirmed;
    if (noise.tx && measuring && measured && !side && noise_confirm(sample, model->min_rtt_us, inflight)) {
        measured->forward_feedback.marks &= ~BBR_FWD_NOISY;
        if (model->mode == BBR_STARTUP) {
            confirmed = *sample;
            confirmed.forward.marks &= ~BBR_FWD_NOISY;
            sample = &confirmed;
        }
    }
    int was_rtt = model->mode == BBR_PROBE_RTT;
    int was_gentle = model->rtt_step.rate != 0, was_deeper = model->rtt_step.second;
    if (rtt_baseline) model->passive.prior_us = 0;
    unsigned skipped = model->passive.skipped;
    unsigned draining = model->udp.draining;
    uint64_t probe = model->udp.deadline_tb ? model->udp.started_tb : 0, drain = model->udp.drain_tb;
    int test_slowdown = slowdown.enabled && !slowdown.done && measured && !side && measuring;
    if (test_slowdown) slowdown_ack(model, sample, *cwnd, pacing, mss, inflight, limited);
#ifdef ETCP_FOUR_STATE_TEST
    if (d && sample->is_native_udp)
        four_state_ack(&ep[side].control[path], model, sample, cwnd, pacing, mss, inflight, limited);
    else
#endif
        __real_bbr_main(model, sample, cwnd, pacing, mss, inflight, limited);
    if (test_slowdown && slowdown.start_tb && !slowdown.done) {
        model->startup_queue_us = 0;
        if (slowdown.reduce && slowdown.timer && *pacing > slowdown.cap) {
            slowdown.restore = *pacing;
            *pacing = slowdown.cap;
        }
    }
    if (slowdown.enabled && measured && !side && measuring && was_rtt && model->mode != BBR_PROBE_RTT) {
        const struct bbr_rtt_hold* h = &model->passive.hold;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet RTT check t_us=%llu result=%s base_us=%u hold_min_us=%u count=%u span_us=%llu breaks=%u",
            (unsigned long long)(get_time_us() - started), model->diag_rtt.result ? model->diag_rtt.result : "unknown",
            model->min_rtt_us, model->passive.hold_min_us, h->count, (unsigned long long)(h->count ? h->last_us - h->first_us : 0), h->breaks);
    }
    if (flow_file && d && ((!draining && model->udp.draining) || (boot && !model->bootstrap_active)))
        record_flow_change(measured, side, path, sample, boot, probe, drain);
    if (video_seed && !side) {
        if (!was_rtt && model->mode == BBR_PROBE_RTT) video_probes++;
        if (!was_gentle && model->rtt_step.rate) video_gentle++;
        if (!was_deeper && model->rtt_step.second) video_deeper++;
        if (was_gentle && model->mode != BBR_PROBE_RTT) video_confirmed++;
        if (video_bimodal && measuring && sample->rtt_us && sample->rtt_us != UINT32_MAX) {
            unsigned slow = sample->rtt_us >= 70000;
            unsigned base = slow ? 70000 : 40000;
            if (sample->rtt_us >= base && sample->rtt_us < base + 15000) {
                if (!video_delivery.samples[slow]++ || sample->rtt_us < video_delivery.min_us[slow])
                    video_delivery.min_us[slow] = sample->rtt_us;
            }
            if (get_time_us() - started >= 5000000 && model->min_rtt_us > video_delivery.max_base_us)
                video_delivery.max_base_us = model->min_rtt_us;
        }
    }
    // Считаем решения сразу. Кольцо для GUI хранит восемь событий, а фаза теста может выдать больше.
    if (model == cruise_events.model && !paced && model->udp.paced_recovery && sample->rx_source == BBR_RX_FLIGHT)
        cruise_events.flight_recoveries++;
    if (d) {
        struct ETCP_LINK* l = measured;
        if (model->diag_wait && !strcmp(model->diag_wait, "delivery-rate-Bps")) d->rate_wait++;
        if (model->passive.skipped != skipped)
            diagnostic_decision(l, "passive-rtt", "drained", "CRUISE", "CRUISE", sample, old_cwnd, *cwnd, get_time_us());
        diagnostic_observe(d, l);
        diagnostic_bbr_events(l, side, path, event_start, sample);
        if (paced != model->udp.paced_recovery)
            diagnostic_decision(l, "recovery", model->udp.paced_recovery ? bbr_rx_source_name(sample) : "confirmed-handoff",
                "", bbr_diag_phase_name(bbr_diagnostic_phase(model)), sample, old_cwnd, *cwnd, get_time_us());
        if (boot && sample->is_native_udp) {
            const char* why = !model->bootstrap_active ? "seed" : *cwnd > old_cwnd ? "pair-credit" : !sample->bootstrap_rate ? "no-pair" :
                !sample->rtt_us ? "no-rtt" : !sample->acked_bytes ? "no-acked-data" : "no-delivery-interval";
            diagnostic_decision(l, "bootstrap", why, "BOOTSTRAP", model->bootstrap_active ? "BOOTSTRAP" : "STARTUP", sample, old_cwnd, *cwnd, get_time_us());
        }
        uint64_t now = get_time_us();
        if (model->diag_wait &&
            (!last_wait[side][path] || strcmp(last_wait[side][path], model->diag_wait) || now - last_wait_us[side][path] >= 1000000)) {
            diagnostic_decision(l, "wait", model->diag_wait, "", bbr_diag_phase_name(bbr_diagnostic_phase(model)), sample, old_cwnd, *cwnd, now);
            last_wait_us[side][path] = now;
        }
        last_wait[side][path] = model->diag_wait;
        diagnostic_sample(d, model, sample, limited);
    }
    if (!log_bbr_samples) return;
    uint64_t now = get_time_us();
    for (int side = 0; side < 2; side++) for (struct ETCP_LINK* l = ep[side].conn ? ep[side].conn->links : NULL; l; l = l->next) {
        if (l->bbr != model) continue;
        for (unsigned p = 0; p < path_count; p++) {
            if (ss_get_port(&l->remote_addr) != dummynet_get_listen_port(channels[p]) || now < sample_logged[side][p] + 100000) continue;
            sample_logged[side][p] = now;
            const struct dummynet_stats* ds = dummynet_get_stats(channels[p], side);
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "BBR %s mask=%x side=%d path=%u mode=%u cycle=%u sample=%u/%uus rtt=%u "
                "min_rtt=%u inflight=%u cwnd=%u pace=%u hi=%u lo=%u app=%d limited=%d DATA_MSS=%u "
                "bw_q16=%u/%u bw_lo=%u extra=%u/%u startup_budget_us=%u queue_max_us=%llu time_ms=%llu measuring=%u", case_name, enabled_mask,
                side, p, model->mode, model->cycle_idx, sample->delivered, sample->interval_us, sample->rtt_us,
                model->min_rtt_us, inflight, *cwnd, *pacing, model->inflight_hi, model->inflight_lo,
                sample->is_app_limited, limited, mss, model->bw_hi[0], model->bw_hi[1], model->bw_lo,
                model->extra_acked[0], model->extra_acked[1], model->startup_queue_budget_us,
                (unsigned long long)ds->max_queue_delay_us, (unsigned long long)((now-started)/1000), measuring);
        }
    }
}

/* ACK-only может нести повторы, timestamp и статистику потерь; запрос till и burst относятся к control. */
static int diagnostic_ack_only(const struct ETCP_DGRAM* pkt, unsigned ack_size) {
    if (pkt->payload_len || pkt->burst_packet) return 0;
    for (unsigned off = ack_size; off < pkt->data_len;) {
        unsigned remaining = pkt->data_len - off, size = 0;
        if (pkt->data[off] == ETCP_SECTION_TIMESTAMP && remaining >= 5) size = 5;
        if (pkt->data[off] == ETCP_SECTION_ACK_REPEAT) size = etcp_ack_repeat_section_size(pkt->data + off, remaining);
        if (pkt->data[off] == ETCP_SECTION_LOSS_REPORT) size = etcp_loss_report_section_size(pkt->data + off, remaining);
        if (!size) return 0;
        off += size;
    }
    return 1;
}

static unsigned loss_roll(uint64_t x) {
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return (x ^ (x >> 31)) % 1000;
}

/* Один линк. Прямой путь 20 или 50 мс с равными шансами на каждой датаграмме, обратный 20 мс.
 * Независимые добавки 0..3 мс дают два диапазона RTT 40..46 и 70..76 мс до сериализации. */
static uint32_t video_delay(struct dummynet* dn, int direction) {
    CHECK(dn == channels[0]);
    unsigned ordinal = ++video_delivery.serial[direction];
    uint64_t key = ((uint64_t)video_seed << 32) | ((uint64_t)direction << 31) | (1u << 30) | ordinal;
    unsigned slow = direction == DUMMYNET_FORWARD && loss_roll(key) < 500;
    if (direction == DUMMYNET_FORWARD) video_delivery.packets[slow]++;
    return 20 + slow * 30 + loss_roll(key ^ (UINT64_C(1) << 60)) * 4 / 1000;
}

/* Хеш попытки задаёт одинаковые независимые потери при изменении тайминга и числа ACK. */
static int fast_loss_drop(uint32_t seq, uint16_t number) {
    if (!fast_loss_permille || seq < FAST_LOSS_FIRST_SEQ || seq >= FAST_LOSS_FIRST_SEQ + FAST_LOSS_SAMPLES) return 0;
    return loss_roll(((uint64_t)trial_seed << 48) | ((uint64_t)seq << 16) | number) < fast_loss_permille;
}

static int latency_profile_drop(unsigned side, uint64_t key) {
    int lost = loss_roll((UINT64_C(1) << 48) | ((uint64_t)side << 49) | key) < LATENCY_LOSS_PERMILLE;
    latency_profile->frames[side]++; latency_profile->dropped[side] += lost;
    return lost;
}

static uint16_t path_port(unsigned side, unsigned path) {
    if (channels[path]) return dummynet_get_listen_port(channels[path]);
    return ss_get_port(&ep[1-side].sockets[path]->local_addr);
}

static void observe_fault_tx(struct ETCP_LINK* link, const struct trace* trace, unsigned path, uint32_t seq, uint64_t now) {
    uint32_t rto = etcp_tx_rto_us(link);
    if (rto > fault_rto_us[path]) fault_rto_us[path] = rto;
    if (trace->attempts != 1 || !link->tx_stalled) return;
    if (++recovery.fresh_stalled > 8) return;
    for (struct ETCP_LINK* other = link->etcp->links; other; other = other->next) {
        if (other == link) continue;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAULT new DATA on stalled path %s seq=%u path=%u link=%u "
            "elapsed_us=%llu RTO_us=%u other_link=%u up=%u stalled=%u pacing=%u flight=%u/%u",
            case_name, seq, path, link->local_link_id, (unsigned long long)(now-fault_start), rto,
            other->local_link_id, other->link_status, other->tx_stalled, !!other->shaper_timer,
            other->inflight_bytes, other->inflight_lim_bytes);
    }
}

/* TX — после принятия send. RX — до разбора расшифрованного пакета, 1 означает тестовую потерю. */
static int observe_packet(struct ETCP_DGRAM* pkt, struct ETCP_LINK* link, int sending) {
    int side = link->etcp->instance == ep[0].inst ? 0 : 1, path = -1;
    for (unsigned p = 0; p < path_count; p++)
        if ((enabled_mask & (1u << p)) && ss_get_port(&link->remote_addr) == path_port(side, p)) path = p;
    struct diagnostic_interval* tx = path >= 0 && sending ? diagnostic_for(link) : NULL;
    struct rx_observation* observed = &rx_observed[side];
    // При восстановлении пути счётчики точки ACK начинаются заново, даже если адрес прежний.
    if (internet_reverse && path >= 0 && (observed->link_id != link->diagnostic_id || observed->epoch != link->timeline.epoch)) {
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RX observation side=%d link=%llu->%llu epoch=%u->%u previous_RS=%llu previous_ACK=%llu",
            side, (unsigned long long)observed->link_id, (unsigned long long)link->diagnostic_id, observed->epoch, link->timeline.epoch,
            (unsigned long long)observed->parity, (unsigned long long)observed->feedback);
        *observed = (struct rx_observation){.link_id=link->diagnostic_id, .epoch=link->timeline.epoch};
    }
#ifdef ETCP_ADAPTIVE_TEST
    if (path_test.active && path >= 0 && path_packet(pkt, link, sending, side, path)) return 1;
#endif
    if (series_burst && !sending && path >= 0 && (series_burst == 1 ? side :
        !side && pkt->data_len >= ETCP_ACK_BASE_SIZE && pkt->data[0] == ETCP_SECTION_ACK)) {
        uint64_t now = get_time_us();
        if (series_burst == 1) {
            uint64_t key = ((uint64_t)trial_seed << 32) | ++series_ordinal;
            if (!series_remaining && loss_roll(key) < 5) series_remaining = 3 + loss_roll(key ^ (UINT64_C(1) << 60)) % 8;
        } else if (!series_remaining && ack_bursts < 3 && now-measure_start >= 2000000u+4000000u*ack_bursts) {
            series_remaining = series_burst;
            ack_bursts++;
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Reverse ACK loss burst=%u packets=%u path=%d elapsed_us=%llu",
                ack_bursts, series_burst, path, (unsigned long long)(now-measure_start));
        }
        if (series_remaining) {
            unsigned long long t = now-started;
            CHECK(fprintf(delivery_file, "%s,%llu,%llu,0,0,0,%d\n", side ? "drop" : "ack_drop", t, t, path) > 0);
            series_remaining--; series_dropped++;
            return 1;
        }
    }
    if (tx) {
        if (pkt->data_len && pkt->data[0] <= 1) CHECK(pkt->line_bytes == pkt->data_len + SC_ENCRYPT_OVERHEAD + 66u);
        tx->plain_bytes += pkt->data_len;
    }
    if (path >= 0 && !sending) diagnostic_for(link);
    int ack_only = 0;
    if (path >= 0) for (unsigned offset = 0; offset < pkt->data_len;) {
        const uint8_t* data = pkt->data + offset;
        unsigned remaining = pkt->data_len - offset, len;
        switch (data[0]) {
            case ETCP_SECTION_ACK: {
                CHECK(remaining >= ETCP_ACK_BASE_SIZE); len = etcp_ack_wire_size(data); CHECK(len <= remaining);
                if (recovery_log.file && !sending && !side) {
                    if (recovery_log.fault == NET_ACK_LOSS) return 1;
                    recovery_log.ack = 1;
                    recovery_log.sample = 0;
                    recovery_log.report = link->loss_history_next;
                }
                if (fast_loss_active && measuring && sending && side) fast_ack_wire += pkt->line_bytes;
                if (fast_loss_active && data[1] && (sending ? side : !side)) {
                    uint64_t now = get_time_us();
                    for (unsigned n = 0; n < data[1]; n++) {
                        struct etcp_ack_item item = etcp_ack_read_item(data, n);
                        unsigned i = item.seq - FAST_LOSS_FIRST_SEQ;
                        if (i >= FAST_LOSS_SAMPLES) continue;
                        if (sending) {
                            if (data[ETCP_ACK_MARKS_AT] & ETCP_ACK_COMPACT) fast_ack_compact++;
                            else fast_ack_full++;
                        }
                        if (item.attempt != traces[0][item.seq].first_number) continue;
                        if (sending) {
                            fast_acks[i].sent = now;
                            fast_acks[i].hold_us = item.delay_us;
                        } else fast_acks[i].arrived = now;
                    }
                }
                if ((recovery_log.file || (adaptive_rs && measuring)) && !sending && !side) for (unsigned n = 0; n < data[1]; n++) {
                    struct etcp_ack_item item = etcp_ack_read_item(data, n);
                    uint32_t seq = item.seq, delay = item.delay_us;
                    if (recovery_log.file) recovery_event(delay == ETCP_ACK_RS_RECOVERED ? "rs" : "ack",
                        etcp_tx_attempt_id(seq, item.attempt), link->tx_link_serial, 0);
                    if (delay != ETCP_ACK_RS_RECOVERED || !adaptive_rs || !measuring) continue;
                    CHECK(seq < trace_limit);
                    const struct trace* trace = &traces[0][seq];
                    if (!trace->rs_repaired || trace->first_number != item.attempt) continue;
                    rs_comparison.ack_count++;
                    rs_comparison.ack_us += get_time_us() - trace->first_tx;
                }
                struct diagnostic_interval* d = tx;
                if (d) {
                    // Независимая сверка каждой точки ACK с принятыми секциями, включая реальные потери и повторы.
                    if (internet_reverse && data[1]) {
                        struct etcp_ack_point point;
                        CHECK(etcp_ack_read_point(data, &point));
                        uint64_t bytes = point.bytes, created = point.created_us;
                        if (bytes != link->rx_data_bytes + observed->parity + observed->at_point) {
                            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "RX point side=%u ack=%llu DATA=%llu parity=%llu observed=%llu feedback=%llu "
                                "created_us=%llu tx_us=%llu last_data_us=%llu last_parity_us=%llu", side,
                                (unsigned long long)bytes, (unsigned long long)link->rx_data_bytes, (unsigned long long)link->rx_parity_bytes,
                                (unsigned long long)observed->parity, (unsigned long long)observed->at_point,
                                (unsigned long long)created, (unsigned long long)get_time_us(),
                                (unsigned long long)link->rx_data_time_us, (unsigned long long)link->rx_parity_time_us);
                            CHECK(bytes == link->rx_data_bytes + observed->parity + observed->at_point);
                        }
                    }
                    ack_only = diagnostic_ack_only(pkt, len);
                    // База ACK есть в каждой сессионной датаграмме. В DATA и служебных считаем только добавку.
                    unsigned extra = len - ETCP_ACK_BASE_SIZE;
                    if (pkt->payload_len) {
                        if (extra || pkt->ack_repeat_offset) d->piggy_packets++;
                        d->piggy_bytes += extra;
                    } else if (ack_only) {
                        d->ack_only_packets++;
                        d->ack_only_wire += pkt->line_bytes;
                    } else {
                        d->control_packets++;
                        d->other_ack_bytes += extra;
                    }
                    uint32_t oldest_delay = 0;
                    for (unsigned n = 0; n < data[1]; n++) {
                        uint32_t delay = etcp_ack_read_item(data, n).delay_us;
                        if (delay == ETCP_ACK_RS_RECOVERED) continue;
                        d->ack_entries++; d->ack_delay_sum += delay;
                        if (delay > oldest_delay) oldest_delay = delay;
                        if (delay > d->ack_delay_max) d->ack_delay_max = delay;
                        if (ack_only) {
                            d->ack_only_entries++; d->ack_only_delay_sum += delay;
                            if (!link->ack_reply_pending && delay < 2000) d->early_ack_entries++;
                        }
                    }
                    if (ack_only && data[1] && !link->ack_reply_pending) {
                        d->ordinary_ack_packets++;
                        int till_due = link->etcp->ack_till_deadline_us && link->etcp->ack_till_deadline_us <= get_time_us();
                        const struct ACK_PACKET* first = (const struct ACK_PACKET*)link->ack_q->head;
                        int full = first && first->group && link->ack_q->count >= first->group;
                        if (!till_due && !full && first && oldest_delay < first->hold_us) d->early_ack_packets++;
                    }
                }
                break;
            }
            case ETCP_SECTION_PATH_CHECK:
            case ETCP_SECTION_PATH_ECHO: len = ETCP_PATH_SECTION_SIZE; break;
            case ETCP_SECTION_ACK_REQUEST:
                if (recovery_log.file && !sending && side) recovery_log.reply[path]++;
                len = 1;
                break;
            case ETCP_SECTION_FORWARD_REF: len = ETCP_FORWARD_REF_SIZE; break;
            case ETCP_SECTION_ACK_REPEAT:
                len = etcp_ack_repeat_section_size(data, remaining);
                CHECK(len);
                if (tx) {
                    CHECK(offset == pkt->ack_repeat_offset);
                    tx->repeat_bytes += len;
                    if (pkt->payload_len) {
                        tx->repeat_piggy += len;
                        tx->piggy_bytes += len;
                    } else if (!ack_only) tx->other_ack_bytes += len;
                }
                break;
            case ETCP_SECTION_LOSS_REPORT: len = etcp_loss_report_section_size(data, remaining); CHECK(len); break;
            case ETCP_SECTION_RS_REPORT:
                len = etcp_rs_feedback_size(data, remaining); CHECK(len);
                if (internet_reverse && len < remaining)
                    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "RS_REPORT prefix bytes=%u next_section=%u remaining=%u", len, data[len], remaining-len);
                break;
            case ETCP_SECTION_GAP:
                len = etcp_gap_section_size(data, remaining); CHECK(len);
                if (recovery_log.detail && sending == side) {
                    // Один GAP может назвать несколько отправок. Номер на пути связывает запрос с tx.
                    uint64_t first = 0;
                    for (unsigned i = 0; i < 8; i++) first |= (uint64_t)data[1+i] << (8*i);
                    for (unsigned i = 0; i < 8u*data[9]; i++) {
                        if (!(data[ETCP_GAP_HEADER_SIZE+i/8] & (1u << (i%8)))) continue;
                        const char* event = !sending ? "gap-rx" : pkt->gap_repeat_mask ? "gap-repeat" : "gap-tx";
                        recovery_event(event, first+i, path, pkt->line_bytes);
                    }
                }
                if (fast_loss_active && sending) fast_loss_gap_packets++;
                if (sending && latency_profile && latency_profile->measuring) {
                    latency_profile->gap_packets++; latency_profile->gap_bytes += len;
                    if (pkt->gap_repeat_mask) { latency_profile->repeat_packets++; latency_profile->repeat_bytes += len; }
                }
                break;
            case ETCP_SECTION_TIMESTAMP: len = 5; break;
            case ETCP_SECTION_MEAS_TS: len = 9; break;
            case ETCP_SECTION_MEAS_RESP: len = 13; break;
            case ETCP_SECTION_FILLER: CHECK(remaining >= 3); len = 3 + data[1] + (data[2] << 8); break;
            case ETCP_SECTION_RS_BLOCK:
            case ETCP_SECTION_PAYLOAD: {
                if (internet_reverse && !sending) observed->at_point = observed->feedback;
                const uint8_t* ident = data + 1;
                unsigned header = ETCP_PAYLOAD_HEADER_SIZE;
                struct rs_flight* flight = NULL;
                if (data[0] == ETCP_SECTION_RS_BLOCK) {
                    struct etcp_rs_block block;
                    CHECK(etcp_rs_parse(data, remaining, &block));
                    if (internet_reverse && adaptive_rs && (sending ? !side : side)) {
                        flight = &rs_flights[block.base % RS_FLIGHT_WINDOW];
                        if (sending && !block.index) {
                            *flight = (struct rs_flight){.base = block.base};
                            struct etcp_rs_profile p = etcp_rs_get_profile(link);
                            if (p.k == block.n - block.r && p.r == block.r) flight->prediction = p.wait_us;
                        }
                        if (flight->base != block.base) DEBUG_ERROR(DEBUG_CATEGORY_DEBUG,
                            "RS trace slot mismatch t_us=%llu tx=%d base=%llu symbol=%u K=%u R=%u slot_base=%llu slot_rx=%u",
                            (unsigned long long)(get_time_us() - started), sending, (unsigned long long)block.base,
                            block.index, block.n - block.r, block.r, (unsigned long long)flight->base, flight->received);
                        CHECK(flight->base == block.base);
                        uint64_t* sent = &flight->sent[block.index];
                        if (sending) *sent = get_time_us();
                        else if (*sent && flight->received < (unsigned)(block.n - block.r)) {
                            if (*sent > flight->last_tx) flight->last_tx = *sent;
                            if (++flight->received == (unsigned)(block.n - block.r)) flight->ready_rx = get_time_us();
                            *sent = 0; // Повторная доставка того же символа не увеличивает ранг.
                        }
                    }
                    if (block.index >= block.n - block.r) {
                        if (tx) { tx->rs_parity += remaining; tx->parity_line += pkt->line_bytes; }
                        if (!sending) {
                            struct diagnostic_interval* d = diagnostic_for(link);
                            if (d) d->parity_rx += pkt->line_bytes;
                        }
                        if (internet_reverse) {
                            if (sending) parity_out[side] += pkt->line_bytes;
                            else observed->parity += pkt->line_bytes;
                        }
                        if (internet_reverse && measuring && sending && !side && !rs_first_parity_us)
                            rs_first_parity_us = get_time_us() - measure_start;
                        return 0;
                    }
                    ident = data + ETCP_RS_HEADER_SIZE; header = ETCP_RS_HEADER_SIZE + ETCP_RS_SYMBOL_HEADER_SIZE;
                }
                CHECK(remaining >= header);
                uint32_t seq = (uint32_t)ident[0] | ((uint32_t)ident[1] << 8) | ((uint32_t)ident[2] << 16) | ((uint32_t)ident[3] << 24);
                CHECK(seq < ((sending ? side : 1-side) ? TRACE_COUNT : trace_limit));
                struct trace* trace = &traces[sending ? side : 1-side][seq];
                uint64_t now = get_time_us();
                uint16_t number = (uint16_t)ident[4] | ((uint16_t)ident[5] << 8);
                if (recovery_log.file && !sending && side) {
                    uint64_t id = etcp_tx_attempt_id(seq, number);
                    if (seq == recovery_log.drop_seq && number == trace->first_number) {
                        recovery_event("drop", id, 0, 0);
                        recovery_log.drop_seq = 0;
                        return 1;
                    }
                    recovery_event("rx", id, 0, 0);
                }
                if (fast_loss_active && !sending && side == 1 && fast_loss_drop(seq, 1 + number - trace->first_number)) return 1;
                if (latency_profile && !sending && latency_profile_drop(side, ((uint64_t)seq << 16) | (1 + number - trace->first_number)))
                    return 1;
                if (!sending && flow_file && diagnostic_active && now <= started + 1000000) {
                    CHECK(fprintf(flow_file, "%u,%u,%d,data,%llu,0,0,%u,0,0,0,0,0,0,0,0,0,%llu\n", diagnostic_trial, 1-side, path,
                        (unsigned long long)pkt->udp_read_us, remaining - header, (unsigned long long)etcp_tx_attempt_id(seq,number)) > 0);
                }
                if (!sending) rx_trigger[side] = seq;
                if (sending) {
                    struct diagnostic_interval* d = diagnostic_for(link);
                    if (d) {
                        d->tx_data += remaining - header; d->data_packets++;
                        if (!d->data_min_line || pkt->line_bytes < d->data_min_line) d->data_min_line = pkt->line_bytes;
                        if (pkt->line_bytes > d->data_max_line) d->data_max_line = pkt->line_bytes;
                        d->short_data += pkt->line_bytes < 800;
                        if (trace->attempts) { d->retries++; d->retry_bytes += remaining-header; d->retry_line += pkt->line_bytes; }
                        else if (trace->admitted_us && trace->queued_us) {
                            uint64_t admission = trace->admitted_us-trace->queued_us, ready = now-trace->admitted_us;
                            d->first_sends++; d->admission_us += admission; d->ready_us += ready;
                            if (admission > d->admission_max) d->admission_max = admission;
                            if (ready > d->ready_max) d->ready_max = ready;
                        }
                    }
                    if (measuring && fault_start && !side && trace->retry_ready) {
                        uint64_t wait = now - trace->retry_ready; recovery.retry_count++;
                        if (wait > recovery.ready_wait_us) { recovery.ready_wait_us = wait; recovery.ready_seq = seq; }
                    }
                    if (trace->attempts++ && measuring) traffic[side][path].retries++;
                    trace->path_history = (trace->path_history << 2) | (unsigned)path;
                    if (!trace->first_tx) {
                        if (delivery_file && !side) path_fresh[path]++;
                        trace->first_tx = now; trace->first_path = path; trace->first_number = number;
                        if (flight) { trace->rs_wait_us = flight->prediction; trace->rs_base = flight->base; }
                        if (fast_loss_active) trace->first_rto_us = etcp_tx_rto_us(link);
                    } else if (!trace->first_retry_tx) trace->first_retry_tx = now;
                    /* Адаптивный UDP начинает отсчёт RTO перед send, до вызова наблюдателя. */
                    trace->last_tx = pkt->attempt && pkt->attempt->sent_at_us ? pkt->attempt->sent_at_us : now;
                    trace->last_number = number; trace->last_path = path; trace->retry_ready = 0;
                    if (measuring && fault_start && !side) observe_fault_tx(link, trace, path, seq, now);
                    if (measuring) traffic[side][path].data += remaining - header;
                } else if (!trace->first_rx) {
                    if (delivery_file && measuring && side && number == trace->first_number) {
                        rx_originals++;
                        if (seq < rx_highest) rx_reordered++;
                        else rx_highest = seq;
                    }
                    if (measuring && trace->rs_repaired) {
                        if (number == trace->first_number) {
                            // На пути с джиттером декодер мог опередить целый исходный пакет.
                            rs_comparison.originals++;
                            rs_comparison.original_lead_us += now - trace->rs_repaired;
                            rs_comparison.original_estimate_us += trace->rs_wait_us;
                            rs_comparison.original_send_us += trace->rs_send_us;
                        } else {
                            rs_comparison.retry_count++;
                            rs_comparison.retry_lead_us += now - trace->rs_repaired;
                        }
                    }
                    if (diagnostic_active) diagnostic_stats[1-side][path].fresh_rx += remaining - header;
                    if (video_bimodal && measuring && side) {
                        if (seq < video_delivery.last_packet) video_delivery.reordered++;
                        else video_delivery.last_packet = seq;
                    }
                    trace->first_rx = now;
                    trace->first_rx_number = number;
                    if (measuring && trace->rs_wait_us && number == trace->first_number && !trace->restored) {
                        rs_comparison.direct++;
                        rs_comparison.transit_us += now - trace->first_tx;
                    }
                    if (measuring) traffic[1-side][path].rx_unique += remaining - header;
                    if (measuring && fault_start && side && trace->last_number == number && trace->last_path == path) {
                        uint64_t elapsed = now - trace->last_tx, base = profiles[path].rtt_ms * 500ULL;
                        uint64_t extra = elapsed > base ? elapsed - base : 0;
                        if (extra > recovery.transit_extra_us) { recovery.transit_extra_us = extra; recovery.transit_seq = seq; }
                    }
                }
                if (fault_start && (seq == fault_seq || (sending && trace->attempts > 1 && fault_trace_count++ < 32)))
                    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAULT trace dir=%d seq=%u path=%d tx=%d attempts=%u elapsed_us=%llu", side,
                        seq, path, sending, trace->attempts, (unsigned long long)(now - fault_start));
                return 0; // PAYLOAD занимает последний остаток датаграммы.
            }
            default: len = remaining; break;
        }
        if (tx) {
            if (data[0] == ETCP_SECTION_FILLER) tx->filler += len;
            if (data[0] == ETCP_SECTION_ACK || data[0] == ETCP_SECTION_ACK_REPEAT || data[0] == ETCP_SECTION_GAP ||
                data[0] == ETCP_SECTION_PATH_CHECK || data[0] == ETCP_SECTION_PATH_ECHO ||
                data[0] == ETCP_SECTION_ACK_REQUEST || data[0] == ETCP_SECTION_LOSS_REPORT || data[0] == ETCP_SECTION_RS_REPORT)
                tx->ack_bytes += len;
        }
        CHECK(len <= remaining); offset += len;
    }
    // DATA и RS завершают разбор выше. Отдельные ACK входят в точку RX только у адаптивного пути.
    if (internet_reverse && link->adaptive && path >= 0 && !sending && pkt->data_len && pkt->data[0] == ETCP_SECTION_ACK)
        observed->feedback += pkt->line_bytes;
    return latency_profile && !sending && latency_profile_drop(side, (UINT64_C(1) << 47) | ++latency_profile->control[side]);
}

void __real_etcp_conn_input(struct ETCP_DGRAM*);
struct delayed_input { struct ETCP_DGRAM* pkt; struct ETCP_LINK* link; struct delayed_input* next; uint64_t due_us; };
static struct { struct delayed_input *head, *tail; } fast_loss_fifo[2];

// Результат обработки всей датаграммы, включая ACK_TILL и поздние ACK без живой физической попытки.
static void measure_input(struct ETCP_DGRAM* pkt) {
    struct ETCP_CONN* conn = pkt->link->etcp;
    __real_etcp_conn_input(pkt);
    if (!thaw.start || conn != ep[0].conn || thaw.seen >= thaw.through || conn->rx_ack_till <= thaw.seen) return;
    uint64_t now = get_time_us();
    if (!thaw.advances) {
        thaw.first = now;
        thaw.retries = conn->diagnostic_retries;
    } else if (now-thaw.last > thaw.gap) thaw.gap = now-thaw.last;
    thaw.after_first = conn->diagnostic_retries-thaw.retries;
    thaw.advances++;
    thaw.last = now;
    thaw.seen = conn->rx_ack_till;
    DEBUG_TRACE(DEBUG_CATEGORY_ETCP, "HOLD ACK_TILL elapsed_us=%llu till=%u target=%u advances=%u retries=%llu",
        (unsigned long long)(now-thaw.start), thaw.seen, thaw.through, thaw.advances, (unsigned long long)thaw.after_first);
}

/* received_us — ранняя метка сокета, в стенде fast-loss это момент прибытия в искусственный канал на стороне RX. */
static void dispatch_input(struct ETCP_DGRAM* pkt) {
    struct diagnostic_interval* d = diagnostic_for(pkt->link);
    if (d && pkt->received_us) {
        uint64_t now = get_time_us();
        if (now >= pkt->received_us) { d->input_packets++; d->input_sum_us += now - pkt->received_us; }
    }
    struct ETCP_CONN* conn = pkt->link->etcp;
    uint64_t retired = conn->diagnostic_ack_repeat_acks;
    measure_input(pkt);
    if (d && (conn == ep[0].conn || conn == ep[1].conn)) d->repeat_retired += conn->diagnostic_ack_repeat_acks - retired;
}

/* Удерживаем пакет/линк/conn до запланированной доставки, не блокируя сетевой uasync. */
static void delayed_input_ready(void* arg) {
    struct delayed_input* input = arg;
    struct ETCP_LINK* link = input->link;
    struct ETCP_CONN* c = link->etcp;
    pending_inputs--;
    if (!input->due_us || !observe_packet(input->pkt, link, 0)) dispatch_input(input->pkt);
    else memory_pool_free(c->instance->pkt_pool, input->pkt);
    etcp_link_release(link); etcp_conn_ref_free(c); u_free(input);
}

void __wrap_etcp_conn_input(struct ETCP_DGRAM* pkt) {
    if (!fast_loss_delay_us && observe_packet(pkt, pkt->link, 0)) {
        memory_pool_free(pkt->link->etcp->instance->pkt_pool, pkt); return;
    }
    if (input_delay_tb || fast_loss_delay_us) {
        struct delayed_input* input = u_calloc(1, sizeof(*input)); CHECK(input);
        input->pkt = pkt; input->link = pkt->link;
        CHECK(!etcp_conn_ref_take(pkt->link->etcp)); pkt->link->active_users++; pending_inputs++;
        if (!pkt->received_us) pkt->received_us = get_time_us();
        if (fast_loss_delay_us) {
            unsigned side = pkt->link->etcp->instance == ep[1].inst;
            input->due_us = get_time_us() + fast_loss_delay_us;
            if (latency_profile || video_seed) {
                uint64_t* wire = latency_profile ? latency_profile->wire_ready_us : video_wire_ready;
                unsigned kbps = latency_profile ? LATENCY_LINK_KBPS : profiles[0].kbps;
                uint64_t start = pkt->received_us, ready = wire[side];
                if (ready > start) start = ready;
                unsigned bytes = pkt->line_bytes;
                if (attempts_file) record_wait(NULL, 1-side, pkt->received_us, start - pkt->received_us, bytes);
                ready = start + (bytes * 8000u + kbps - 1) / kbps;
                wire[side] = ready;
                input->due_us = ready + fast_loss_delay_us;
                if (video_jitter_us && measuring && pkt->received_us >= started) {
                    // Свой шум на каждом направлении и каждой миллисекунде. Сохраняем порядок DATA и ACK.
                    uint64_t slot = ((uint64_t)video_seed << 36) | ((uint64_t)side << 32) | ((pkt->received_us - started) / 1000);
                    input->due_us += loss_roll(slot) * (video_jitter_us / 2) / 1000;
                    if (fast_loss_fifo[side].tail && input->due_us < fast_loss_fifo[side].tail->due_us)
                        input->due_us = fast_loss_fifo[side].tail->due_us;
                }
            }
            pkt->received_us = input->due_us;
            if (fast_loss_fifo[side].tail) fast_loss_fifo[side].tail->next = input;
            else fast_loss_fifo[side].head = input;
            fast_loss_fifo[side].tail = input;
        } else CHECK(uasync_set_timeout(ua, input_delay_tb, input, delayed_input_ready, "test_rx_delivery"));
        return;
    }
    dispatch_input(pkt);
}

/* Одинаковые дедлайны не меняют порядок. Реальные UDP/crypto очереди работают до этой задержки. */
static void fast_loss_poll(const char* phase) {
    // У FIFO есть собственный срок доставки. В обычном epoll_wait даже один такт округляется до 1 мс.
    if (video_realtime) test_clock_poll(ua, 0);
    else if (video_seed && !crypto_threads) test_clock_poll_local_io(ua, 1);
    else test_clock_poll(ua, latency_profile ? 0 : 10);
    uint64_t now = get_time_us();
    for (unsigned side = 0; side < 2; side++) while (fast_loss_fifo[side].head && fast_loss_fifo[side].head->due_us <= now) {
        struct delayed_input* input = fast_loss_fifo[side].head;
        fast_loss_fifo[side].head = input->next;
        if (!input->next) fast_loss_fifo[side].tail = NULL;
        delayed_input_ready(input);
    }
    if (now - diagnostic_last_us >= diagnostic_period_us) diagnostic_snapshot(phase);
    if (latency_profile) nanosleep(&(struct timespec){.tv_nsec = 100000}, NULL);
    if (video_realtime) nanosleep(&(struct timespec){.tv_nsec = 50000}, NULL);
}

void __real_etcp_rx_note_data_at(struct ETCP_LINK*, uint64_t, uint64_t);
void __wrap_etcp_rx_note_data_at(struct ETCP_LINK* link, uint64_t serial, uint64_t now_us) {
    if (fast_loss_disabled) return;
    const struct ETCP_LINK_ORDER* order = &link->rx_order;
    uint64_t previous = ((uint64_t)order->stream << 32) | order->highest;
    __real_etcp_rx_note_data_at(link, serial, now_us);
    if (!recovery_log.detail || link->etcp != ep[1].conn || serial >> 32 != previous >> 32 || serial <= previous + 1) return;
    // Отделяем решение на приёмнике от задержки отправки запроса и его доставки обратно.
    recovery_event("hole", previous+1, serial-previous-1, order->reordered);
    uint64_t wait = order->gap_due_us > now_us ? order->gap_due_us-now_us : 0;
    for (uint64_t i = previous+1; i < serial && i-previous <= ETCP_LINK_MAX_GAP; i++) {
        unsigned bit = (uint32_t)i % ETCP_LINK_ORDER_WINDOW;
        if (order->gaps[bit/8] & (1u << (bit%8))) recovery_event("gap-ready", i, order->pending, wait);
    }
}

void __real_etcp_rs_history_changed(struct ETCP_LINK*);
void __wrap_etcp_rs_history_changed(struct ETCP_LINK* link) {
    // Видим те же отчёты, что и подбор RS, даже при работе без проверочных пакетов.
    if ((thaw.serial || recovery_log.file) && link->etcp == ep[0].conn) {
        unsigned* report = recovery_log.file ? &recovery_log.report : &thaw.report;
        while (*report != link->loss_history_next) {
            const struct ETCP_LOSS_SAMPLE* sample = &link->loss_history[*report];
            *report = (*report+1) % ETCP_LOSS_HISTORY_SIZE;
            char bits[ETCP_LOSS_WINDOW_PACKETS+1];
            for (unsigned i = 0; i < ETCP_LOSS_WINDOW_PACKETS; i++) bits[i] = '0'+((sample->mask[i/8] >> (i%8)) & 1);
            bits[ETCP_LOSS_WINDOW_PACKETS] = 0;
            if (recovery_log.file) {
                CHECK(fprintf(recovery_log.file, "%llu,loss,0,%llu,%s\n", (unsigned long long)(sample->reported_us-started),
                    (unsigned long long)sample->end_serial, bits) > 0);
                continue;
            }
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "Network loss window elapsed_us=%llu end_serial=%llu lost=%u mask=%s",
                (unsigned long long)(sample->reported_us-thaw.start), (unsigned long long)sample->end_serial, sample->lost, bits);
            if (sample->end_serial >= thaw.serial) { thaw.serial = 0; break; }
        }
    }
    if ((!internet_reverse || adaptive_rs) && !fast_loss_active && !latency_profile) __real_etcp_rs_history_changed(link);
}

unsigned __real_etcp_rx_gap_repeat_snapshot(const struct ETCP_LINK*, int, uint8_t*, uint64_t*, uint8_t*);
unsigned __wrap_etcp_rx_gap_repeat_snapshot(const struct ETCP_LINK* link, int max_bytes, uint8_t* bitmap, uint64_t* first, uint8_t* slots) {
    if (gap_repeats_disabled) { *slots = 0; return 0; }
    return __real_etcp_rx_gap_repeat_snapshot(link, max_bytes, bitmap, first, slots);
}

void __real_etcp_tx_complete(struct ETCP_DGRAM*, int);
void __wrap_etcp_tx_complete(struct ETCP_DGRAM* pkt, int success) {
    if (success) observe_packet(pkt, pkt->link, 1);
    struct ETCP_LINK* link = pkt->link;
#ifdef ETCP_ADAPTIVE_TEST
    struct ETCP_TX_ATTEMPT* attempt = success && diagnostic_active ? pkt->attempt : NULL;
    uint64_t check_us = link->adaptive ? link->adaptive->check_us : 0;
    uint64_t paid = link->adaptive ? link->adaptive->paid : 0;
#endif
    uint64_t id = (attempts_file || flow_file) && diagnostic_active && success && pkt->attempt ? pkt->attempt->attempt_id : 0;
    __real_etcp_tx_complete(pkt, success);
#ifdef ETCP_ADAPTIVE_TEST
    if (diagnostic_active && link->adaptive) {
        uint64_t charged = link->adaptive->paid - paid;
        if (charged != (success ? pkt->line_bytes : 0)) {
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "BBR charge path=%u success=%d charged=%llu line=%u DATA=%u parity=%u ACK=%u",
                link->local_link_id, success, (unsigned long long)charged, pkt->line_bytes, pkt->payload_len, pkt->rs_parity_bytes, pkt->ack_count);
            CHECK(charged == (success ? pkt->line_bytes : 0));
        }
    }
    if (success && diagnostic_active && (attempt || pkt->rs_parity_bytes || pkt->retry_probe || recovery_log.file)) {
        unsigned side = link->etcp->instance == ep[1].inst;
        if (recovery_log.file && !side && attempt)
            recovery_event("tx", attempt->attempt_id, attempt->link_serial, attempt->ll.len);
        struct diagnostic_interval* d = diagnostic_for(link);
        CHECK(d);
        unsigned path = d - diagnostic_stats[side];
        unsigned wire = pkt->line_bytes;
        if (recovery_log.file && side && recovery_log.reply[path]) {
            recovery_event("reply", recovery_log.reply[path], path, wire);
            recovery_log.reply[path] = 0;
        }
        if (check_us && (attempt || pkt->retry_probe)) {
            uint64_t sent = attempt ? attempt->sent_at_us : get_time_us();
            if (sent < check_us)
                DEBUG_ERROR(DEBUG_CATEGORY_ETCP, "Early path check side=%u path=%u seq=%u retry=%u request=%u queued=%u flight=%u "
                    "stalled=%u check_in_us=%llu transport_due_us=%llu",
                    side, path, attempt ? attempt->seq : 0, attempt ? attempt->is_retry : 0, pkt->retry_probe,
                    link->queued_retries, link->inflight_packets, link->tx_stalled,
                    (unsigned long long)(check_us - sent), (unsigned long long)link->retry_due_us);
            CHECK(sent >= check_us);
            if (recovery_log.file && !side)
                recovery_event("check", attempt ? attempt->attempt_id : 0, check_us-started, wire);
        }
        if (attempt || pkt->rs_parity_bytes) {
            uint32_t bytes = pkt->line_bytes;
            CHECK(bytes >= 84);
            // Проба начинается на TX. До следующего ACK может уже сработать защита от молчания.
            if (link->bbr->diag_seq != decisions[side][path].seq) diagnostic_bbr_events(link, side, path, UINT64_MAX, NULL);
        }
    }
#endif
    if (id) {
        unsigned side = link->etcp->instance == ep[1].inst;
        struct diagnostic_interval* d = diagnostic_for(link);
        struct ETCP_TX_ATTEMPT* a = (struct ETCP_TX_ATTEMPT*)queue_find_data_by_index(link->attempts, &id);
        CHECK(d && a && a->sent_at_us);
        if (flow_file) CHECK(fprintf(flow_file, "%u,%u,%u,tx,%llu,%llu,0,%u,0,0,0,0,0,0,0,0,0,%llu\n",
            diagnostic_trial, side, (unsigned)(d - diagnostic_stats[side]), (unsigned long long)a->sent_at_us,
            (unsigned long long)a->link_serial, (unsigned)a->ll.len, (unsigned long long)id) > 0);
        if (attempts_file) CHECK(fprintf(attempts_file, "%u,%s,%u,%u,tx,%llu,%llu,%u,0,0,0,0,0,%u,%u,%u,0,%u,%u\n",
            diagnostic_trial, case_name, side, (unsigned)(d - diagnostic_stats[side]), (unsigned long long)a->sent_at_us,
            (unsigned long long)id, a->ll.len, link->bbr->min_rtt_us, link->bbr->udp.safe_rate, bbr_diagnostic_phase(link->bbr),
            a->is_retry, (unsigned)pkt->line_bytes) > 0);
    }
}

/* При извлечении из input_queue callbacks могут вложенно подать следующий фрагмент до присвоения seq.
 * Буфер dgram сохраняет идентичность от normalizer до send_q. */
int __real_queue_data_put(struct ll_queue*, struct ll_entry*);
int __wrap_queue_data_put(struct ll_queue* q, struct ll_entry* entry) {
    if (recovery_log.detail && q == ep[1].conn->output_queue)
        recovery_event("release", ((struct ETCP_FRAGMENT*)entry)->seq, 0, entry->len);
    if (diagnostic_active) for (unsigned side = 0; side < 2; side++) if (q == ep[side].conn->input_queue) {
        if (queued_count[side] == queued_capacity[side]) {
            unsigned cap = queued_capacity[side] ? queued_capacity[side] * 2 : 8;
            struct queued_fragment* rows = u_realloc(queued_fragments[side], cap * sizeof(*rows)); CHECK(rows);
            queued_fragments[side] = rows; queued_capacity[side] = cap;
        }
        queued_fragments[side][queued_count[side]++] = (struct queued_fragment){entry->dgram, get_time_us()};
    }
    return __real_queue_data_put(q, entry);
}

/* Возврат логического DATA в send_q. Срок RTO проверяется для повторов, поставленных таймером. */
int __real_queue_data_put_with_index(struct ll_queue*, struct ll_entry*);
int __wrap_queue_data_put_with_index(struct ll_queue* q, struct ll_entry* entry) {
    if (recovery_log.detail && q == ep[1].conn->recv_q)
        recovery_event("accept", ((struct ETCP_FRAGMENT*)entry)->seq, ep[1].conn->last_delivered_id, entry->len);
    if (diagnostic_active) for (unsigned side = 0; side < 2; side++) if (q == ep[side].conn->input_send_q) {
        struct INFLIGHT_PACKET* p = (struct INFLIGHT_PACKET*)entry;
        CHECK(p->seq < (side ? TRACE_COUNT : trace_limit));
        if (!p->last_attempt_id) {
            struct trace* t = &traces[side][p->seq];
            for (unsigned i = 0; i < queued_count[side]; i++) if (queued_fragments[side][i].data == entry->dgram) {
                t->queued_us = queued_fragments[side][i].at_us;
                queued_fragments[side][i] = queued_fragments[side][--queued_count[side]]; break;
            }
            t->admitted_us = get_time_us();
            if (recovery_log.detail && !side)
                recovery_event("ready", p->seq, t->queued_us ? t->queued_us-started : 0, entry->len);
        }
    }
    if (measuring && fault_start && ep[0].conn && q == ep[0].conn->input_send_q) {
        struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)entry;
        if (packet->last_attempt_id && packet->last_link) {
            CHECK(packet->seq < TRACE_COUNT && !packet->active_attempts);
            struct trace* trace = &traces[0][packet->seq];
            struct ETCP_LINK* link = packet->last_link;
            uint64_t now = get_time_us(); trace->retry_ready = now;
            CHECK(trace->last_tx && trace->last_number == (uint16_t)packet->last_attempt_id);
            if (!link->closing && link == expiring_link) {
                uint32_t rto = expiring_rto_us;
                uint32_t next = etcp_tx_rto_us(link);
                if (rto != next || now - trace->last_tx < rto)
                    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAULT timer %s link=%u seq=%u attempt=%u age_us=%llu expired_us=%u next_us=%u",
                        case_name, link->local_link_id, packet->seq, trace->last_number, (unsigned long long)(now - trace->last_tx), rto, next);
                CHECK(now - trace->last_tx >= rto);
                uint64_t due = trace->last_tx + rto;
                if (expiring_due_us > due && expiring_due_us - due > recovery.rebased_us)
                    recovery.rebased_us = expiring_due_us - due;
                if (due < expiring_due_us) due = expiring_due_us;
                uint64_t late = now > due ? now - due : 0;
                recovery.rto_count++;
                if (late > recovery.rto_late_us) { recovery.rto_late_us = late; recovery.late_seq = packet->seq; }
                for (unsigned p = 0; p < path_count; p++)
                    if (ss_get_port(&link->remote_addr) == dummynet_get_listen_port(channels[p]) && rto > fault_rto_us[p])
                        fault_rto_us[p] = rto;
            }
        }
    }
    int result = __real_queue_data_put_with_index(q, entry);
    if (!result && recovery_log.detail && q == ep[0].conn->input_send_q) {
        const struct INFLIGHT_PACKET* p = (const struct INFLIGHT_PACKET*)entry;
        if (p->last_attempt_id) recovery_event("retry-ready", p->last_attempt_id, p->seq, p->retrans_req_count);
    }
    if (!result && diagnostic_active) for (unsigned side = 0; side < 2; side++)
        for (struct ETCP_LINK* l = ep[side].conn->links; l; l = l->next)
            if (q == l->ack_q) {
                struct diagnostic_interval* d = diagnostic_for(l); // Запись видна до немедленной отправки ACK.
                const struct ACK_PACKET* ack = (const struct ACK_PACKET*)entry;
                if (!d || (!internet_reverse && !delivery_file) || !ack->recovered) continue;
                CHECK(ack->seq < (side ? trace_limit : TRACE_COUNT));
                struct trace* t = &traces[1-side][ack->seq];
                struct ETCP_LINK* tx = ep[1-side].conn->links;
                unsigned path = (unsigned)(d - diagnostic_stats[side]);
                while (tx && ss_get_port(&tx->remote_addr) != path_port(1-side, path)) tx = tx->next;
                CHECK(tx);
                int first = !t->first_rx && !t->restored;
                int active = first && t->first_number == (uint16_t)ack->attempt_id && queue_find_data_by_index(tx->attempts, &ack->attempt_id);
                if (first && measuring && side) {
                    CHECK(t->first_tx && get_time_us() >= t->first_tx);
                    uint64_t elapsed = get_time_us() - t->first_tx;
                    rs_repair_sum_us += elapsed; rs_first_count++;
                    if (t->rs_wait_us && t->first_number == (uint16_t)ack->attempt_id) {
                        const struct rs_flight* flight = &rs_flights[t->rs_base % RS_FLIGHT_WINDOW];
                        CHECK(flight->base == t->rs_base && flight->last_tx >= t->first_tx && flight->ready_rx >= flight->last_tx);
                        t->rs_repaired = t->first_tx + elapsed;
                        CHECK(t->rs_repaired >= flight->ready_rx);
                        t->rs_send_us = flight->last_tx - t->first_tx;
                        rs_comparison.matched++;
                        rs_comparison.estimate_us += t->rs_wait_us;
                        rs_comparison.send_us += t->rs_send_us;
                        rs_comparison.timely += t->rs_send_us <= etcp_rs_test_target_us;
                        rs_comparison.decode_us += t->rs_repaired - flight->ready_rx;
                        rs_comparison.observed_us += elapsed;
                    }
                }
                d->rs_repairs++; d->rs_first += first; d->rs_active += active; t->restored = 1;
                DEBUG_TRACE(DEBUG_CATEGORY_DEBUG, "RS repair side=%u seq=%u first=%d original_active=%d sends=%u",
                    side, ack->seq, first, active, t->attempts);
            }
    return result;
}

struct ETCP_LINK* __real_etcp_loadbalancer_select_link(struct ETCP_CONN*, uint32_t, const struct INFLIGHT_PACKET*);
struct ETCP_LINK* __wrap_etcp_loadbalancer_select_link(struct ETCP_CONN* conn, uint32_t bytes, const struct INFLIGHT_PACKET* retry) {
    // Только для новых DATA стенд оставляет в синхронном выборе путь с меньшей долей.
    // Все проверки окна и pacing выполняет штатный код. Повторы выбирают путь самостоятельно.
    struct ETCP_LINK* skip = NULL;
    if (split_links[0] && conn == ep[0].conn && bytes && !retry) {
        skip = split_links[path_fresh[0] <= path_fresh[1]];
        CHECK(!skip->policy_retiring);
        skip->policy_retiring = 1;
    }
    struct ETCP_LINK* selected = __real_etcp_loadbalancer_select_link(conn, bytes, retry);
    if (skip) skip->policy_retiring = 0;
    if (bytes && diagnostic_active) for (struct ETCP_LINK* l = conn->links; l; l = l->next) {
        struct diagnostic_interval* d = diagnostic_for(l);
        if (!d) continue;
        d->searches++;
        d->window_blocked += bytes > l->inflight_lim_bytes || l->inflight_bytes > l->inflight_lim_bytes - bytes;
        d->pacer_blocked += l->shaper_timer != NULL;
    }
    if (!measuring || !fault_start || conn != ep[0].conn || !retry || !selected || !retry->last_link) return selected;
    int previous = -1, chosen = -1;
    for (unsigned p = 0; p < path_count; p++) {
        if (ss_get_port(&retry->last_link->remote_addr) == dummynet_get_listen_port(channels[p])) previous = p;
        if (ss_get_port(&selected->remote_addr) == dummynet_get_listen_port(channels[p])) chosen = p;
    }
    if (previous < 0 || chosen < 0 || !(fault_paths & (1u << previous)) || !(fault_paths & (1u << chosen))) return selected;
    for (struct ETCP_LINK* healthy = conn->links; healthy; healthy = healthy->next) for (unsigned p = 0; p < path_count; p++) {
        if ((fault_paths & (1u << p)) || ss_get_port(&healthy->remote_addr) != dummynet_get_listen_port(channels[p])) continue;
        int full = bytes > healthy->inflight_lim_bytes || healthy->inflight_bytes > healthy->inflight_lim_bytes - bytes;
        if (retry_choice_count == sizeof(retry_choices) / sizeof(retry_choices[0])) { retry_choice_dropped++; continue; }
        retry_choices[retry_choice_count++] = (struct retry_choice){.elapsed_us=get_time_us() - fault_start,
            .seq=retry->seq, .attempt=retry->attempt_count, .previous=previous, .selected=chosen, .healthy=p,
            .initialized=healthy->initialized, .up=healthy->link_status, .pacing=healthy->shaper_timer != NULL, .full=full,
            .inflight=healthy->inflight_bytes, .cwnd=healthy->inflight_lim_bytes, .total_attempts=conn->active_attempts};
    }
    return selected;
}

static unsigned message_size(unsigned seq) {
    static const unsigned sizes[] = {96, 1024, 192, 768, 384, 1024, 512, 960};
    return mixed_messages ? sizes[seq % (sizeof(sizes)/sizeof(sizes[0]))] : sizeof(struct message);
}

static void receive_message(struct ETCP_CONN* conn, struct ll_entry* entry) {
    int side = conn->instance == ep[0].inst ? 0 : 1;
    struct endpoint* dest = &ep[side];
    unsigned size = message_size(dest->received);
    CHECK(entry->len == size && size <= sizeof(struct message));
    struct message msg; memcpy(&msg, entry->dgram, size);
    CHECK(msg.cmd == CMD && msg.from == 1-side && msg.seq == dest->received);
    for (unsigned i = 0; i < size - offsetof(struct message, body); i++) CHECK(msg.body[i] == (uint8_t)(msg.seq * 3 + msg.from + i));
    dest->received++; dest->bytes += size;
    uint64_t now = get_time_us();
    if (recovery_log.detail && side) recovery_event("message", msg.seq, size, msg.enqueued-started);
    if (delivery_file && side && internet_source_kbps && delivery_frame(dest->received) != delivery_frame(dest->received + 1)) {
        CHECK(fprintf(delivery_file, "frame,%llu,%llu,0,0,0,0\n", (unsigned long long)(msg.enqueued - started),
            (unsigned long long)(now - started)) > 0);
    }
    if (video_seed && side && video_delivery.received < video_frames && dest->received == video_delivery.end[video_delivery.received]) {
        unsigned frame = video_delivery.received++;
        video_delivery.delay_us[frame] = now - (started + frame * 1000000ULL / VIDEO_FPS);
        if (frame) {
            uint64_t step = now - video_delivery.last_us;
            if (step > video_delivery.max_step_us) video_delivery.max_step_us = step;
            if (step > 30000) video_delivery.gaps++;
        }
        video_delivery.last_us = now;
    }
    if (measuring && (!latency_profile || msg.seq >= LATENCY_WARMUP_PACKETS)) {
        uint64_t gap = now - dest->last_delivery, latency = now - msg.enqueued;
        if (gap > dest->max_gap) dest->max_gap = gap;
        if (latency > dest->max_latency) {
            dest->max_latency = latency; dest->max_latency_msg = msg.seq;
            dest->max_latency_fragment = conn->last_delivered_id + 1; dest->max_latency_trigger = rx_trigger[side];
            dest->max_latency_enqueued = msg.enqueued; dest->max_latency_delivered = now;
            struct trace* trigger = &traces[1-side][rx_trigger[side]];
            dest->max_latency_trigger_tx = trigger->first_tx; dest->max_latency_attempts = trigger->attempts;
            dest->max_latency_paths = trigger->path_history;
        }
        dest->latency_hist[latency / 1000 < 10000 ? latency / 1000 : 10000]++; dest->samples++;
    }
    dest->last_delivery = now;
    queue_dgram_free(entry); queue_entry_free(entry);
}

static void create_endpoint(unsigned side) {
    char config[2048], listeners[768] = "";
    for (unsigned p = 0; p < path_count; p++) {
        char text[160]; snprintf(text, sizeof(text), "[server:p%u]\naddr=127.0.0.1:0\ntype=public\n", p);
        strcat(listeners, text);
    }
    snprintf(config, sizeof(config), "[global]\nmy_node_name=multipath-%u\nmy_public_key=%s\nmy_private_key=%s\n"
        "keepalive_interval=100\nkeepalive_timeout=2000\nkeepalive_adaptive=0\nauto_sockets=no\n"
        "crypto_tx_threads=%u\ncrypto_rx_threads=%u\n"
        "[allowed_keys]\nallow_all=1\n%s",
        side, pubkeys[side], privkeys[side], crypto_threads, crypto_threads, listeners);
    ep[side].inst = utun_instance_create_from_str(ua, config); CHECK(ep[side].inst);
    CHECK(utun_core_start(ep[side].inst) == 0);
    CHECK(etcp_bind(ep[side].inst, CMD, receive_message) == 0);
    for (unsigned p = 0; p < path_count; p++) {
        char name[16]; snprintf(name, sizeof(name), "p%u", p);
        ep[side].sockets[p] = test_etcp_bound_socket(ep[side].inst, name);
    }
}

/* Когда сокеты и эмулятор в одном event loop, проверяем сокеты без реального ожидания, чтобы оно не задерживало таймеры. */
static void poll_channels(void) {
    if (video_seed && fast_loss_delay_us) fast_loss_poll("video");
    else if (crypto_threads) test_clock_poll(ua, 10);
    else test_clock_poll_local_io(ua, 10);
}

static void setup(const struct profile* settings, unsigned count, unsigned mask) {
    diagnostic_trial++; diagnostic_initial_failures = failures;
    CHECK(!pending_inputs);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Multipath RX delivery: case=%s delay_tb=%u", case_name, input_delay_tb);
    memset(ep, 0, sizeof(ep)); memset(channels, 0, sizeof(channels));
    memset(default_traces, 0, sizeof(default_traces)); memset(traffic, 0, sizeof(traffic));
    memset(next_message, 0, sizeof(next_message));
    memset(sample_logged, 0, sizeof(sample_logged));
    memset(last_timing, 0, sizeof(last_timing));
    memset(&recovery, 0, sizeof(recovery)); memset(fault_rto_us, 0, sizeof(fault_rto_us));
    memset(rx_trigger, 0, sizeof(rx_trigger));
    fault_paths = 0;
    retry_choice_count = retry_choice_dropped = 0;
    path_count = count; enabled_mask = mask; measuring = 0; fault_start = 0; fault_trace_count = 0;
    memcpy(profiles, settings, count * sizeof(*settings));
    ua = uasync_create(); CHECK(ua);
    create_endpoint(0); create_endpoint(1);
    for (unsigned p = 0; p < count; p++) {
        if (!(mask & (1u << p))) continue;
        if (!fast_loss_delay_us) {
            channels[p] = dummynet_create(ua, "127.0.0.1", 0); CHECK(channels[p]);
            if (video_bimodal) dummynet_set_delay_sampler(channels[p], video_delay);
            if (flow_file) dummynet_set_release_observer(channels[p], record_release);
            if (attempts_file || diagnostic_file || delivery_file) dummynet_set_wait_observer(channels[p], record_wait);
            for (int dir = 0; dir < 2; dir++) CHECK(dummynet_set_direction(channels[p], dir, settings[p].rtt_ms / 2, settings[p].random_ms,
                settings[p].kbps, 512, settings[p].loss_permille, "127.0.0.1", ss_get_port(&ep[1-dir].sockets[p]->local_addr)) == 0);
        }
        struct TOPO_ADDR4 addr = { .protocol = TOPO_PROTO_UDP, .port = path_port(0, p) };
        uint32_t ip = htonl(INADDR_LOOPBACK); memcpy(addr.addr, &ip, sizeof(ip));
        struct TOPO_NODE peer = { .node_id = ep[1].inst->node_id, .node_name = "multipath-peer", .v4_addrs = &addr };
        memcpy(peer.public_key, ep[1].inst->my_keys.public_key, SC_PUBKEY_SIZE);
        struct NODE_CONN_DIRECT* extra = NULL;
        CHECK(node_conn_direct_open_node(ep[0].inst, peer.node_id, NULL, NULL, &extra, &peer, ep[0].sockets[p]) >= 0);
        if (!ep[0].owner) ep[0].owner = extra;
        else node_conn_direct_close(extra);
    }
    uint64_t end = get_time_us() + 10000000;
    int ready = 0;
    while (get_time_us() < end) {
        poll_channels(); ready = 1;
        for (int i = 0; i < 2; i++) {
            ep[i].conn = instance_find_conn(ep[i].inst, ep[1-i].inst->node_id);
            struct ETCP_CONN* c = ep[i].conn;
            if (!c || !c->initialized || !c->links_up || c->session_required || c->reinit_pending) { ready = 0; continue; }
            for (unsigned p = 0; p < count; p++) if (mask & (1u << p)) {
                int found = 0;
                for (struct ETCP_LINK* l = c->links; l; l = l->next)
                    if (ss_get_port(&l->remote_addr) == path_port(i, p) && l->initialized && l->link_status) found++;
                if (found != 1) ready = 0;
            }
        }
        if (ready) break;
    }
    CHECK(ready);
    struct TOPO_NODE peer = { .node_id = ep[0].inst->node_id, .node_name = "held-peer" };
    memcpy(peer.public_key, ep[0].inst->my_keys.public_key, SC_PUBKEY_SIZE);
    CHECK(node_conn_direct_open_node(ep[1].inst, peer.node_id, NULL, NULL, &ep[1].owner, &peer, NULL) >= 0);
    started = get_time_us();
    for (int i = 0; i < 2; i++) ep[i].last_delivery = started;
    memset(diagnostic_stats, 0, sizeof(diagnostic_stats)); memset(diagnostic_previous, 0, sizeof(diagnostic_previous));
    memset(last_wait, 0, sizeof(last_wait));
    for (unsigned side = 0; side < 2; side++) prior_app_bytes[side] = ep[1-side].bytes;
    diagnostic_count = 0; diagnostic_last_us = started; diagnostic_active = diagnostic_file != NULL;
    for (unsigned side = 0; side < 2; side++) for (unsigned p = 0; p < path_count; p++) if (mask & (1u << p)) {
        if (channels[p]) diagnostic_previous[side][p] = *dummynet_get_stats(channels[p], side);
        for (struct ETCP_LINK* l = ep[side].conn->links; l; l = l->next)
            if (ss_get_port(&l->remote_addr) == path_port(side, p)) {
                diagnostic_prior_counts[side][p] = timeline_counts(l);
                decisions[side][p] = (struct decision_cursor){l->diagnostic_id, l->timeline.epoch, l->bbr->diag_seq};
            }
    }
}

/* Обратная функция накопленного объёма источника. Внутри ступени подача увеличена с 60% до 75%. */
static uint64_t source_due(uint64_t number) {
    if (delivery_file) return started + delivery_frame(number) * 1000000 / DELIVERY_FPS;
    uint64_t work = number * sizeof(struct message) * 8000, rate = internet_source_kbps;
    if (source_load.rise_us) {
        uint64_t initial = (source_load.rise_us - started) * rate;
        uint64_t high = (source_load.fall_us - source_load.rise_us) * (rate * 5 / 4);
        if (work > initial + high) return source_load.fall_us + (work - initial - high) / rate;
        if (work > initial) return source_load.rise_us + (work - initial) / (rate * 5 / 4);
    }
    return started + work / rate;
}

/* Неотправленный хвост вычисляется по расписанию даже при полном входе ETCP. В drain подача прекращается. */
static void source_sample(uint64_t now) {
    while (source_due(source_load.ready + 1) <= now) source_load.ready++;
    CHECK(source_load.ready >= ep[0].sent);
    uint64_t pending = source_load.ready - ep[0].sent;
    uint64_t age = pending ? (now - source_due(ep[0].sent + 1)) / 1000 : 0;
    if (measuring && age > source_load.peak_ms) source_load.peak_ms = age;
    if (source_load.fall_us && now >= source_load.fall_us && !pending && !source_load.drained_us) source_load.drained_us = now;
    if (source_load.feedback & 1) etcp_tx_set_stream_queue(ep[0].conn, pending * sizeof(struct message));
    if (!source_load.enabled || now < source_load.next_us) return;
    source_load.next_us = now + 100000;
    struct ETCP_CONN *conn = ep[0].conn;
    struct stream_rs_sample s = {.now_ms = now / 1000, .tx = etcp_rs_tx_snapshot(conn, now),
        .pending = pending * sizeof(struct message), .oldest_ms = age, .sent = ep[0].sent * sizeof(struct message),
        .blocked = pending && conn->send_input_q->count >= 4};
    if (!(source_load.feedback & 2)) s.tx.forward = (struct etcp_forward_queue){0};
    struct stream_rs_budget *b = &source_load.budget;
    enum stream_rs_decision d = stream_rs_budget_update(b, &s);
    if (d == STREAM_RS_KEEP) return;
    source_load.changes++; source_load.rollbacks += d == STREAM_RS_ROLLBACK;
    if (d == STREAM_RS_REDUCE || d == STREAM_RS_ROLLBACK) {
        if (b->forward_growth_us) source_load.forward_cuts++;
        if (!source_load.first_cut_ms) source_load.first_cut_ms = (now - started) / 1000;
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet budget t_ms=%llu action=%s pending_B=%llu transport_B=%llu age_ms=%llu "
        "fresh_Bps=%llu parity_Bps=%llu growth_Bps=%llu limit_Bps=%u hold_ms=%u forward_us=%u forward_growth_us=%u",
        (unsigned long long)((now - started) / 1000), d == STREAM_RS_REDUCE ? "reduce" : d == STREAM_RS_PROBE ? "probe" :
        d == STREAM_RS_RELEASE ? "release" : "rollback", (unsigned long long)s.pending, (unsigned long long)s.tx.queued,
        (unsigned long long)age, (unsigned long long)b->fresh_Bps, (unsigned long long)b->parity_Bps,
        (unsigned long long)b->growth_Bps, b->limit.parity_Bps, b->hold_ms, s.tx.forward.delay_us, b->forward_growth_us);
    etcp_rs_set_budget(conn, b->limit);
}

/* Ограниченная очередь источника: latency не скрывается за неограниченным накоплением тестовых сообщений. */
static void produce(unsigned side) {
    struct endpoint* source = &ep[side];
    uint64_t now = get_time_us();
    if (low_load && now < next_message[side]) return;
    if (video_seed && video_frames < VIDEO_SECONDS * VIDEO_FPS && now >= started + video_frames * 1000000ULL / VIDEO_FPS) {
        video_due += 12 + loss_roll(((uint64_t)video_seed << 32) | video_frames) % 17;
        video_delivery.end[video_frames++] = video_due;
    }
    for (unsigned budget = 0; budget < 64 && source->conn->send_input_q->count < feed_limit; budget++) {
        if (video_seed && source->sent >= video_due) break;
        uint64_t due_us = internet_source_kbps ? source_due(source->sent + 1) : now;
        if (side && series_reverse_kbps) due_us = started + (source->sent + 1ULL) * sizeof(struct message) * 8000 / series_reverse_kbps;
        if (now < due_us) break;
        if (latency_profile) {
            uint64_t due = latency_profile->source_start_us + (source->sent + 1) * sizeof(struct message) * UINT64_C(8000000) / LATENCY_SOURCE_BPS;
            if (now < due || source->sent >= LATENCY_WARMUP_PACKETS + LATENCY_SAMPLE_PACKETS) break;
        } else if (fast_loss_delay_us && source->sent >= 16 + (now - fast_loss_start_us) / 256) break;
        if (source->sent - ep[1-side].received >= 2048) break;
        struct ll_entry* entry = ll_alloc_lldgram(sizeof(struct message)); CHECK(entry);
        struct message msg = { .cmd = CMD, .from = side, .seq = source->sent, .enqueued = due_us };
        for (unsigned i = 0; i < sizeof(msg.body); i++) msg.body[i] = msg.seq * 3 + side + i;
        entry->len = message_size(msg.seq);
        memcpy(entry->dgram, &msg, entry->len);
        if (recovery_log.detail && !side) recovery_event("submit", msg.seq, entry->len, due_us-started);
        CHECK(etcp_send(source->conn, entry) == 0); source->sent++;
        if (low_load) {
            next_message[side] = recovery_log.fault == NET_SINGLE ? UINT64_MAX : now + source_period_us;
            break;
        }
    }
}

static void snapshot(const char* phase) {
    diagnostic_snapshot(phase);
    uint64_t now = get_time_us();
    for (int side = 0; side < 2; side++) {
        struct ETCP_CONN* conn = ep[side].conn;
        for (struct ETCP_LINK* l = conn->links; l; l = l->next) {
            uint64_t occupied = 0; unsigned packets = 0;
            for (struct ll_entry* e = l->attempts->head; e; e = e->next) { occupied += e->len; packets++; }
            CHECK(l->inflight_bytes == occupied && l->inflight_packets == packets);
            int p = -1;
            for (unsigned j = 0; j < path_count; j++)
                if (ss_get_port(&l->remote_addr) == dummynet_get_listen_port(channels[j])) p = j;
            if (p < 0) continue;
            const struct dummynet_stats* ds = dummynet_get_stats(channels[p], side);
            if (csv) fprintf(csv, "%s,%x,%s,%llu,%d,%d,%u,%u,%u,%u,%u,%u,%d,%d,%llu,%llu,%llu,%u,%llu,%llu,%d,%u,%llu\n",
                case_name, enabled_mask, phase, (unsigned long long)((now-started)/1000), side, p, l->rtt_last, l->bandwidth,
                l->inflight_bytes, l->inflight_lim_bytes, conn->max_link_rtt_tb, conn->jitter, conn->input_send_q->count,
                conn->recv_q->count, (unsigned long long)ds->serialized_line_bytes, (unsigned long long)traffic[side][p].rx_unique,
                (unsigned long long)traffic[side][p].retries, ds->queue_size,
                (unsigned long long)ep[1-side].bytes, (unsigned long long)ep[1-side].max_gap,
                ep[1-side].conn->recv_q->count, ep[1-side].conn->last_delivered_id+1, (unsigned long long)ds->dropped);
        }
        CHECK(conn->unacked_bytes == conn->input_send_q->total_bytes + conn->input_wait_ack->total_bytes);
    }
}

// На границе этапа берём один срез. Расписание шейпера привязано к абсолютному времени.
static void run_until(uint64_t end, int sending, const char* phase) {
    uint64_t next_snapshot = get_time_us();
    if (delivery_file) next_snapshot += diagnostic_period_us;
    while (get_time_us() < end) {
        if (sending) { produce(0); if (bidirectional) produce(1); }
        if (sending && internet_source_kbps) source_sample(get_time_us());
        poll_channels();
#ifdef ETCP_ADAPTIVE_TEST
        if (path_test.active) for (struct ETCP_LINK* l = ep[0].conn->links; l; l = l->next) sample_path(l);
#endif
        for (int i = 0; i < 2; i++) CHECK(ep[i].conn->state != 2 && !ep[i].conn->reinit_pending);
        if (next_snapshot < end && get_time_us() >= next_snapshot) {
            snapshot(phase);
            if (delivery_file) {
                uint64_t now = get_time_us();
                next_snapshot += (1 + (now-next_snapshot)/diagnostic_period_us) * diagnostic_period_us;
            } else next_snapshot = get_time_us() + (diagnostic_file ? diagnostic_period_us : 100000);
        }
        if (!sending && ep[0].sent == ep[1].received && ep[1].sent == ep[0].received &&
            !ep[0].conn->unacked_bytes && !ep[1].conn->unacked_bytes && !pending_inputs) break;
    }
    diagnostic_snapshot(phase);
}

static void run_for(unsigned ms, int sending, const char* phase) {
    run_until(get_time_us() + ms * 1000ULL, sending, phase);
}

static void begin_measure(void) {
    measure_start = get_time_us(); measuring = 1;
    memset(traffic, 0, sizeof(traffic));
    for (int i = 0; i < 2; i++) {
        ep[i].max_gap = ep[i].max_latency = ep[i].samples = 0; ep[i].last_delivery = measure_start;
        memset(ep[i].latency_hist, 0, sizeof(ep[i].latency_hist));
    }
    for (unsigned p = 0; p < path_count; p++) if (channels[p]) dummynet_reset_stats(channels[p], -1);
    memset(diagnostic_previous, 0, sizeof(diagnostic_previous));
}

static void expect_at(int side, int path, int passed, const char* requirement, uint64_t actual, uint64_t limit) {
    CHECK(fprintf(checks_file, "%u,%s,%x,%llu,%d,%d,%d,%llu,%llu,\"",
        diagnostic_active ? diagnostic_trial : 0, case_name, enabled_mask,
        (unsigned long long)(diagnostic_active ? get_time_us() - started : 0), side, path, !!passed,
        (unsigned long long)actual, (unsigned long long)limit) > 0);
    for (const char* p = requirement; *p; p++) {
        if (*p == '"') CHECK(fputc('"', checks_file) != EOF);
        CHECK(fputc(*p, checks_file) != EOF);
    }
    CHECK(fputs("\"\n", checks_file) != EOF);
    if (passed) return;
    failures++;
    DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "FAIL %s side=%d path=%d: %s actual=%llu limit=%llu", case_name, side, path, requirement,
        (unsigned long long)actual, (unsigned long long)limit);
}

static void expect(int passed, const char* requirement, uint64_t actual, uint64_t limit) {
    expect_at(-1, -1, passed, requirement, actual, limit);
}

static uint64_t percentile(const struct endpoint* endpoint, unsigned percent) {
    uint64_t sum = 0, target = (endpoint->samples * percent + 99) / 100;
    if (!target) return 0;
    for (unsigned ms = 0; ms <= 10000; ms++) {
        sum += endpoint->latency_hist[ms];
        if (sum >= target) return ms;
    }
    return 10000;
}

static void teardown(void) {
    measuring = 0;
    diagnostic_active = 0; diagnostic_flush();
    for (unsigned side = 0; side < 2; side++) {
        u_free(queued_fragments[side]); queued_fragments[side] = NULL; queued_count[side] = queued_capacity[side] = 0;
    }
    // Уничтожаем и активные delay/HOLD пакеты: эмуляторы не должны пережить свои endpoints.
    for (unsigned p = 0; p < path_count; p++) { dummynet_destroy(channels[p]); channels[p] = NULL; }
    for (int i = 0; i < 2; i++) node_conn_direct_close(ep[i].owner);
    uasync_drain_immediate(ua);
    for (int i = 0; i < 2; i++) { utun_instance_destroy(ep[i].inst); ep[i].inst = NULL; }
    uasync_poll(ua, 0); CHECK(ua->timer_alloc_count == ua->timer_free_count); uasync_destroy(ua, 0);
}

/* Теоретическая полезная полоса при полных DATA без потерь, padding и добавочных записей ACK.
 * Используем постоянный размер заголовков, чтобы повторы или мелкие пакеты не снижали требования теста. */
static unsigned full_data_line_bytes(void) {
    unsigned headers = IP_UDP_OVERHEAD_V4 + SC_ENCRYPT_OVERHEAD + ETCP_ACK_BASE_SIZE + ETCP_PAYLOAD_HEADER_SIZE;
    return etcp_ethernet_line_bytes(headers + ep[0].conn->normalizer->frag_size);
}

static uint64_t full_data_kbps(uint64_t kbps) {
    return kbps * ep[0].conn->normalizer->frag_size / full_data_line_bytes();
}

static uint64_t goodput_goal(uint64_t kbps) {
    return full_data_kbps(kbps) * 85 / 100;
}

static uint64_t forward_line_bytes(unsigned path) {
    return dummynet_get_stats(channels[path], DUMMYNET_FORWARD)->serialized_line_bytes;
}

/* Полезные байты приложения — отдельный критерий; FILLER/повторы не могут улучшить результат. */
static uint64_t measure_rate(const struct profile* settings, unsigned count, unsigned mask, int check_warmup_queue, uint64_t aggregate_min) {
    setup(settings, count, mask); low_load = 0;
    for (unsigned p = 0; p < count; p++) if (channels[p]) dummynet_set_wait_observer(channels[p], record_wait);
    memset(max_wait_us, 0, sizeof(max_wait_us));
    run_for(WARMUP_MS, 1, "warmup");
    uint64_t warmup_queue_us[2][PATHS];
    memcpy(warmup_queue_us, max_wait_us, sizeof(max_wait_us));
    memset(max_wait_us, 0, sizeof(max_wait_us));
    begin_measure();
    uint64_t before[2] = {ep[0].bytes, ep[1].bytes};
    run_for(sample_ms, 1, "steady");
    uint64_t elapsed = get_time_us() - measure_start, rate = 0;
    for (unsigned side = 0; side <= bidirectional; side++) {
        uint64_t useful = (ep[1-side].bytes-before[1-side]) * 8000 / elapsed, capacity = 0, unique_total = 0;
        for (unsigned p = 0; p < count; p++) if (mask & (1u << p)) {
            const struct dummynet_stats* stats = dummynet_get_stats(channels[p], side);
            uint64_t wire = stats->serialized_line_bytes * 8000 / elapsed;
            uint64_t unique = traffic[side][p].rx_unique * 8000 / elapsed;
            uint64_t queue_us = max_wait_us[side][p];
            unique_total += traffic[side][p].rx_unique;
            capacity += settings[p].kbps;
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RATE %s mask=%x dir=%u path=%u RTT=%u BWlim=%u wire=%llu unique=%llu kbps "
                "retries=%llu queue_us=%llu warmup_queue_us=%llu drops=%llu",
                case_name, mask, side, p, settings[p].rtt_ms, settings[p].kbps, (unsigned long long)wire,
                (unsigned long long)unique, (unsigned long long)traffic[side][p].retries, (unsigned long long)queue_us,
                (unsigned long long)warmup_queue_us[side][p], (unsigned long long)stats->dropped);
            expect_at(side, p, wire >= settings[p].kbps * 90 / 100, "wire utilization >=90% (kbps)", wire, settings[p].kbps * 90 / 100);
            uint64_t min_unique = full_data_kbps(settings[p].kbps) * 80 / 100;
            expect_at(side, p, unique >= min_unique, "unique DATA >=80% full DATA ceiling (kbps)", unique, min_unique);
            uint64_t queue_limit = (settings[p].rtt_ms + 20) * 1000ULL + 2ULL * input_delay_tb * 100;
            expect_at(side, p, queue_us <= queue_limit, "queue delay <=base feedback RTT+20ms (us)", queue_us, queue_limit);
            if (check_warmup_queue)
                expect_at(side, p, warmup_queue_us[side][p] <= queue_limit, "cold start queue delay <=base feedback RTT+20ms (us)",
                    warmup_queue_us[side][p], queue_limit);
        }
        uint64_t fresh = unique_total * 8000 / elapsed;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "GOODPUT %s mask=%x dir=%u application=%llu fresh_DATA=%llu capacity=%llu data_ceiling=%llu kbps", case_name, mask, side,
            (unsigned long long)useful, (unsigned long long)fresh, (unsigned long long)capacity, (unsigned long long)full_data_kbps(capacity));
        // Нельзя пройти за счёт выдачи фрагментов, накопленных до начала измерения.
        if (fresh < useful) useful = fresh;
        if (!side) rate = useful;
        uint64_t min_useful = goodput_goal(capacity);
        expect_at(side, -1, useful >= min_useful, "application goodput >=85% full DATA ceiling (kbps)", useful, min_useful);
    }
    measuring = 0;
    run_for(10000, 0, "drain");
    for (int i = 0; i < 2; i++) expect_at(i, -1, ep[i].sent == ep[1-i].received, "complete ordered delivery after drain (messages)",
        ep[1-i].received, ep[i].sent);
    if (aggregate_min) expect(rate >= aggregate_min, "aggregation >=90% sum of solo rates", rate, aggregate_min);
    teardown(); return rate;
}

/* На дальнем пути сначала приходит одно сообщение каждые 20мс, затем источник постоянно готов.
 * Проверяем обе скорости: выход из BOOTSTRAP сам по себе ещё не означает рабочего окна. */
static void periodic_distant(void) {
    const struct profile path = {200, 8000};
    setup(&path, 1, 1); low_load = 1; source_period_us = 20000;
    run_for(WARMUP_MS, 1, "periodic-warmup"); begin_measure();
    uint64_t before = ep[1].bytes, start = get_time_us();
    run_for(3000, 1, "periodic");
    uint64_t rate = (ep[1].bytes - before) * 8000 / (get_time_us() - start);
    uint64_t periodic_min = sizeof(struct message) * 8000ULL * 85 / (source_period_us * 100);
    expect_at(0, 0, rate >= periodic_min, "periodic goodput >=85% offered rate (kbps)", rate, periodic_min);
    low_load = 0; source_period_us = 10000;
    run_for(500, 1, "bulk-start"); before = ep[1].bytes; start = get_time_us();
    run_for(500, 1, "bulk");
    uint64_t bulk_rate = (ep[1].bytes - before) * 8000 / (get_time_us() - start);
    expect_at(0, 0, bulk_rate >= goodput_goal(path.kbps), "bulk second 500ms >=85% DATA ceiling (kbps)", bulk_rate, goodput_goal(path.kbps));
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Periodic-to-bulk RTT_ms=%u capacity_kbps=%u periodic_kbps=%llu bulk_kbps=%llu",
        path.rtt_ms, path.kbps, (unsigned long long)rate, (unsigned long long)bulk_rate);
    run_for(10000, 0, "drain");
    expect(ep[0].sent == ep[1].received, "complete ordered delivery after bulk", ep[1].received, ep[0].sent);
    teardown();
}

static uint64_t fault_rto_budget(unsigned broken) {
    uint64_t total = 0;
    for (unsigned p = 0; p < path_count; p++) if (broken & (1u << p)) total += fault_rto_us[p];
    return total;
}

static uint64_t delivery_limit_us(uint64_t budget) {
    return MAX_GAP_US + (budget > MAX_GAP_US ? budget : 0);
}

/* Не ждём восстановления отказавшего пути: проверяем паузу и скорость пока DROP/HOLD ещё включён. */
static void stalled(const struct profile* settings, unsigned count, unsigned broken, unsigned directions,
                    enum dummynet_mode mode, int sparse, unsigned duration_ms) {
    low_load = sparse;
    watch_fault_timer = 1;
    setup(settings, count, (1u << count)-1);
    run_for(WARMUP_MS, 1, "warmup");
    // Выбираем момент, когда на каждом останавливаемом пути есть действительно неподтверждённый пакет.
    uint64_t deadline = get_time_us() + 2000000;
    unsigned pending = 0;
    fault_seq = 0;
    while (get_time_us() < deadline) {
        pending = 0; fault_seq = 0;
        for (struct ll_entry* entry = ep[0].conn->input_wait_ack->head; entry; entry = entry->next) {
            struct INFLIGHT_PACKET* pkt = (struct INFLIGHT_PACKET*)entry;
            if (!pkt->last_link || ((directions & 1) && traces[0][pkt->seq].first_rx)) continue;
            for (unsigned p = 0; p < count; p++) if ((broken & (1u << p)) &&
                ss_get_port(&pkt->last_link->remote_addr) == dummynet_get_listen_port(channels[p])) {
                // Пакет должен ещё находиться в propagation delay, а не уже лежать в сокете получателя.
                if ((directions & 1) && get_time_us() - traces[0][pkt->seq].first_tx >= settings[p].rtt_ms * 500ULL) continue;
                pending |= 1u << p;
                if (!fault_seq || pkt->seq < fault_seq) fault_seq = pkt->seq;
            }
        }
        if (pending == broken) break;
        run_for(1, 1, "arm-fault");
    }
    CHECK(pending == broken && fault_seq);
    begin_measure(); fault_start = get_time_us(); fault_paths = broken;
    CHECK(data_timer);
    for (struct ETCP_LINK* link = ep[0].conn->links; link; link = link->next)
        for (unsigned p = 0; p < count; p++)
            if (ss_get_port(&link->remote_addr) == dummynet_get_listen_port(channels[p])) fault_rto_us[p] = etcp_tx_rto_us(link);
    uint64_t initial_limit = delivery_limit_us(fault_rto_budget(broken));
    uint32_t epochs[2] = {ep[0].conn->reinit_count, ep[1].conn->reinit_count};
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAULT %s mode=%d paths=%x directions=%x seq=%u duration_ms=%u sparse=%d",
        case_name, mode, broken, directions, fault_seq, duration_ms, sparse);
    for (unsigned p = 0; p < count; p++) if (broken & (1u << p))
        for (unsigned dir = 0; dir < 2; dir++) if (directions & (1u << dir))
            CHECK(dummynet_set_mode(channels[p], dir, mode) == 0);
    uint64_t before = ep[1].bytes;
    run_for(duration_ms > 1000 ? 1000 : duration_ms, 1, "fault-transition");
    uint64_t steady_bytes = ep[1].bytes, steady_start = get_time_us();
    uint64_t steady_unique = 0, healthy_line = 0;
    for (unsigned p = 0; p < count; p++) {
        steady_unique += traffic[0][p].rx_unique;
        if (!(broken & (1u << p))) healthy_line += forward_line_bytes(p);
    }
    if (duration_ms > 1000) run_for(duration_ms - 1000, 1, "fault-steady");
    uint64_t now = get_time_us(), tail_gap = now - ep[1].last_delivery;
    if (tail_gap > ep[1].max_gap) ep[1].max_gap = tail_gap;
    uint64_t capacity = 0;
    for (unsigned p = 0; p < count; p++) if (!(broken & (1u << p))) capacity += settings[p].kbps;
    uint64_t rate = now > steady_start ? (ep[1].bytes-steady_bytes) * 8000 / (now-steady_start) : 0;
    uint64_t unique_now = 0;
    for (unsigned p = 0; p < count; p++) unique_now += traffic[0][p].rx_unique;
    uint64_t fresh_rate = now > steady_start ? (unique_now-steady_unique) * 8000 / (now-steady_start) : 0;
    if (fresh_rate < rate) rate = fresh_rate;
    // Проверяем обработку таймера с фактическим RTO. Отдельно показываем, сколько стоил рост RTO приложению.
    uint64_t rto_budget = fault_rto_budget(broken);
    uint64_t delivery_limit = delivery_limit_us(rto_budget);
    if (ep[1].max_gap > initial_limit || (sparse && ep[1].max_latency > initial_limit))
        DEBUG_WARN(DEBUG_CATEGORY_DEBUG, "FAULT delivery exceeds initial budget %s gap_us=%llu latency_us=%llu "
            "initial_limit_us=%llu adjusted_limit_us=%llu fresh_on_stalled=%u", case_name, (unsigned long long)ep[1].max_gap,
            (unsigned long long)ep[1].max_latency, (unsigned long long)initial_limit, (unsigned long long)delivery_limit, recovery.fresh_stalled);
    for (struct ll_entry* entry = ep[0].conn->input_send_q->head; entry; entry = entry->next) {
        struct INFLIGHT_PACKET* packet = (struct INFLIGHT_PACKET*)entry;
        CHECK(packet->seq < TRACE_COUNT);
        uint64_t ready = traces[0][packet->seq].retry_ready;
        if (ready && now - ready > recovery.ready_wait_us) {
            recovery.ready_wait_us = now - ready; recovery.ready_seq = packet->seq;
        }
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAULT stages %s RTO_count=%llu retry_count=%llu RTO_budget_us=%llu delivery_limit_us=%llu "
        "RTO_late_us=%llu late_seq=%u rebased_us=%llu ready_wait_us=%llu ready_seq=%u transit_extra_us=%llu transit_seq=%u", case_name,
        (unsigned long long)recovery.rto_count, (unsigned long long)recovery.retry_count,
        (unsigned long long)rto_budget, (unsigned long long)delivery_limit,
        (unsigned long long)recovery.rto_late_us, recovery.late_seq, (unsigned long long)recovery.rebased_us,
        (unsigned long long)recovery.ready_wait_us, recovery.ready_seq,
        (unsigned long long)recovery.transit_extra_us, recovery.transit_seq);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAULT result %s delivered=%llu gap_us=%llu p50=%llu p95=%llu p99=%llu max_latency_us=%llu "
        "steady_kbps=%llu healthy_capacity=%llu missing_seq=%u first_rx_us=%llu attempts=%u", case_name,
        (unsigned long long)(ep[1].bytes-before), (unsigned long long)ep[1].max_gap,
        (unsigned long long)percentile(&ep[1], 50), (unsigned long long)percentile(&ep[1], 95),
        (unsigned long long)percentile(&ep[1], 99), (unsigned long long)ep[1].max_latency,
        (unsigned long long)rate, (unsigned long long)capacity, fault_seq,
        (unsigned long long)(traces[0][fault_seq].first_rx > fault_start ? traces[0][fault_seq].first_rx-fault_start : 0),
        traces[0][fault_seq].attempts);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAULT worst %s message=%u fragment=%u trigger=%u trigger_attempts=%u paths_2bit=%08x "
        "enqueued_us=%lld delivered_us=%lld trigger_first_tx_us=%lld latency_us=%llu", case_name,
        ep[1].max_latency_msg, ep[1].max_latency_fragment, ep[1].max_latency_trigger,
        ep[1].max_latency_attempts, ep[1].max_latency_paths,
        (long long)((int64_t)ep[1].max_latency_enqueued - (int64_t)fault_start),
        (long long)((int64_t)ep[1].max_latency_delivered - (int64_t)fault_start),
        (long long)((int64_t)ep[1].max_latency_trigger_tx - (int64_t)fault_start), (unsigned long long)ep[1].max_latency);
    if (duration_ms > 100) expect(ep[1].bytes > before, "delivery during active fault", ep[1].bytes-before, 1);
    expect(recovery.rto_late_us <= MAX_RTO_LATE_US, "RTO processing overhead <=20ms", recovery.rto_late_us, MAX_RTO_LATE_US);
    expect(recovery.ready_wait_us <= MAX_GAP_US, "ready retry waits <=100ms", recovery.ready_wait_us, MAX_GAP_US);
    expect(recovery.transit_extra_us <= MAX_GAP_US, "DATA transit beyond base delay <=100ms", recovery.transit_extra_us, MAX_GAP_US);
#ifdef ETCP_ADAPTIVE_TEST
    expect(ep[1].max_gap <= initial_limit, "pause within pre-fault RTO budget", ep[1].max_gap, initial_limit);
    if (sparse) expect(ep[1].max_latency <= initial_limit, "latency within pre-fault RTO budget", ep[1].max_latency, initial_limit);
#endif
    expect(ep[1].max_gap <= delivery_limit, "delivery pause within profile RTO budget", ep[1].max_gap, delivery_limit);
    if (sparse) expect(ep[1].max_latency <= delivery_limit, "bounded-source latency within profile RTO budget",
        ep[1].max_latency, delivery_limit);
    else if (duration_ms > 1000) {
        uint64_t line_now = 0;
        for (unsigned p = 0; p < count; p++) if (!(broken & (1u << p))) line_now += forward_line_bytes(p);
        uint64_t wire = (line_now - healthy_line) * 8000 / (now - steady_start);
        expect(wire >= capacity * 90 / 100, "fault healthy line utilization >=90%", wire, capacity * 90 / 100);
        expect(rate >= goodput_goal(capacity), "fault steady goodput >=85% healthy DATA ceiling", rate, goodput_goal(capacity));
    }
    for (int i = 0; i < 2; i++) CHECK(ep[i].conn->reinit_count == epochs[i] && ep[i].conn->links_up);
    expect(!retry_choice_dropped, "retry choice trace has no dropped events", retry_choice_dropped, 0);
    for (unsigned n = 0; n < retry_choice_count; n++) {
        const struct retry_choice* c = &retry_choices[n];
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAULT retry-choice %s seq=%u attempt=%u previous=%u selected=%u elapsed_us=%llu "
            "healthy=%u initialized=%u UP=%u pacing_blocked=%u window_full=%u inflight=%u cwnd=%u total_attempts=%u", case_name,
            c->seq, c->attempt, c->previous, c->selected, (unsigned long long)c->elapsed_us,
            c->healthy, c->initialized, c->up, c->pacing, c->full, c->inflight, c->cwnd, c->total_attempts);
    }
    measuring = duration_ms <= 100;
    for (unsigned p = 0; p < count; p++) if (broken & (1u << p))
        for (unsigned dir = 0; dir < 2; dir++) CHECK(dummynet_set_mode(channels[p], dir, DUMMYNET_RUN) == 0);
    run_for(1000, 1, "recovery");
    if (duration_ms <= 100) {
        expect(ep[1].samples > 0, "delivery after short HOLD", ep[1].samples, 1);
        expect(ep[1].max_gap <= MAX_GAP_US, "short HOLD including resume: pause <=100ms", ep[1].max_gap, MAX_GAP_US);
        expect(ep[1].max_latency <= MAX_GAP_US, "short HOLD including resume: latency <=100ms", ep[1].max_latency, MAX_GAP_US);
    }
    measuring = 0;
    run_for(2000, 1, "recovery"); run_for(10000, 0, "drain");
    for (int i = 0; i < 2; i++) expect_at(i, -1, ep[i].sent == ep[1-i].received, "complete delivery after recovery",
        ep[1-i].received, ep[i].sent);
    teardown();
    watch_fault_timer = 0;
    data_timer = NULL;
}

#ifdef ETCP_ADAPTIVE_TEST
// Величина воздействия — время в мс или точное число последовательных датаграмм.
static void path_case(enum path_fault kind, unsigned amount, unsigned kbps, unsigned rtt) {
    struct profile settings[] = {{rtt,kbps},{rtt,kbps}};
    int series = kind == DROP_SERIES || kind == DROP_ACK_SERIES;
    int sustained = kind == HALF_DUPLEX_LOSS || kind == SIZE_LOSS;
    int both = kind == DROP_BOTH || kind == FREEZE_BOTH || kind == PAUSE_LOOP;
    unsigned mask = both ? 3 : 2;
    unsigned directions = kind == HALF_DUPLEX_LOSS ? 1 : 3;
    bidirectional = kind == HALF_DUPLEX_LOSS;
    low_load = 0;
    watch_fault_timer = 1;
    setup(settings, 2, 3);
    run_for(WARMUP_MS, 1, "warmup");
    uint32_t epochs[] = {ep[0].conn->reinit_count, ep[1].conn->reinit_count};
    begin_measure();
    memset(&path_test, 0, sizeof(path_test));
    path_test.active = path_test.injecting = 1;
    path_test.kind = kind;
    if (series) path_test.remaining = amount;
    int emulate = !series && kind != SIZE_LOSS && kind != PAUSE_LOOP;
    if (emulate) for (unsigned p = 0; p < 2; p++) if (mask & (1u << p))
        for (unsigned d = 0; d < 2; d++) if (directions & (1u << d))
            CHECK(dummynet_set_mode(channels[p], d, kind == FREEZE_PATH || kind == FREEZE_BOTH ? DUMMYNET_HOLD : DUMMYNET_DROP) == 0);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "PATH start %s amount=%u kbps=%u rtt_ms=%u", case_name, amount, kbps, rtt);
    if (kind == PAUSE_LOOP) {
        // Часы идут, но главный цикл обоих узлов и эмулятора не получает управления.
        struct UASYNC* idle = uasync_create(); CHECK(idle);
        test_clock_run_for(idle, 10 * amount);
        uasync_destroy(idle, 0);
    } else if (series) {
        while (path_test.remaining && get_time_us()-measure_start < 2000000) run_for(1, 1, "series");
        expect(path_test.drops == amount, "exact datagram loss count", path_test.drops, amount);
    } else run_for(amount, 1, "fault");
    path_test.injecting = 0;
    path_test.restored = get_time_us();
    if (emulate) for (unsigned p = 0; p < 2; p++) if (mask & (1u << p))
        for (unsigned d = 0; d < 2; d++) CHECK(dummynet_set_mode(channels[p], d, DUMMYNET_RUN) == 0);
    if (sustained) {
        expect(path_test.stalls[1] == 1, "sustained failure detected once", path_test.stalls[1], 1);
        expect(path_test.first_stall >= measure_start + 800000, "independent missed checks before stall",
            path_test.first_stall ? path_test.first_stall - measure_start : 0, 800000);
        expect(path_test.checks <= 1 + amount/200, "bounded control rate", path_test.checks, 1 + amount/200);
        if (kind == SIZE_LOSS) {
            expect(path_test.large > 0, "DATA sized checks after failed DATA", path_test.large, 1);
            expect(path_test.trials == 1, "only one DATA trial into size filter", path_test.trials, 1);
        }
    }
    run_for(3000, 1, "resume");
    measuring = 0;
    run_for(10000, 0, "drain");
    path_test.active = 0;
    expect(!path_test.unsafe, "without echo at most one DATA in flight and only without a reserve", path_test.unsafe, 0);
    for (unsigned p = 0; p < 2; p++) {
        expect_at(0, p, !path_test.backoff[p], "no exponential RTO growth with multiple paths", path_test.backoff[p], 0);
        if (!sustained || !p) expect_at(0, p, !path_test.stalls[p], "no false stall", path_test.stalls[p], 0);
        expect_at(0, p, path_test.resumed[p] && path_test.first_ack[p], "fresh DATA delivered on path after fault", path_test.resumed[p], 1);
        expect_at(0, p, !path_test.checking[p] && !path_test.stalled[p], "path available after fault", path_test.checking[p]+path_test.stalled[p], 0);
        expect_at(p, -1, ep[p].sent == ep[1-p].received, "complete ordered delivery", ep[1-p].received, ep[p].sent);
        expect_at(p, -1, ep[p].conn->reinit_count == epochs[p], "no reinit", ep[p].conn->reinit_count, epochs[p]);
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "PATH result %s amount=%u kbps=%u rtt_ms=%u drops=%u drop_span_us=%llu "
        "starts=%u checks=%u large=%u check_bytes=%u echoes=%u trials=%u fallback=%u unsafe=%u "
        "stalls=%u other_stalls=%u other_starts=%u "
        "stall_us=%llu resume_us=%llu gap_us=%llu post_data=%u",
        case_name, amount, kbps, rtt, path_test.drops, (unsigned long long)(path_test.last_drop-path_test.first_drop),
        path_test.starts[1], path_test.checks, path_test.large, path_test.check_bytes, path_test.echoes, path_test.trials,
        path_test.fallback, path_test.unsafe, path_test.stalls[1], path_test.stalls[0], path_test.starts[0],
        (unsigned long long)(path_test.first_stall ? path_test.first_stall-measure_start : 0),
        (unsigned long long)(path_test.first_ack[1] ? path_test.first_ack[1]-path_test.restored : 0),
        (unsigned long long)ep[1].max_gap, path_test.resumed[1]);
    teardown();
    watch_fault_timer = bidirectional = 0;
    data_timer = NULL;
}
#endif

/* Сначала установить стационарную нагрузку. Затем задержать только ACK, простаивать и снова нагрузить DATA. */
static void cruise_probe(void) {
    struct profile setting = {200, 16000};
    low_load = 0; setup(&setting, 1, 1);
    const struct ETCP_LINK* link = ep[0].conn->links;
    const struct bbr* bbr = link->bbr;
    cruise_events.model = bbr; cruise_events.accepted = cruise_events.forward_queue = 0;
    run_for(6000, 1, "cruise-warmup");
    expect(bbr->udp.safe_rate && bbr->udp.safe_cwnd, "UDP entered controlled CRUISE", bbr->mode, BBR_PROBE_BW);
    unsigned warmup_accepted = cruise_events.accepted;
    /* Изолировать обратную задержку от очереди, которую могла оставить успешная проба предельной полосы. */
    CHECK(dummynet_set_direction(channels[0], DUMMYNET_FORWARD, 100, 0, setting.kbps * 2, 512, 0,
        "127.0.0.1", ss_get_port(&ep[1].sockets[0]->local_addr)) == 0);
    run_for(1000, 1, "cruise-clear-forward");
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "CRUISE probes accepted warmup=%u clear_forward=%u safe_Bps=%u safe_cwnd=%u events=%llu",
        warmup_accepted, cruise_events.accepted - warmup_accepted, bbr->udp.safe_rate, bbr->udp.safe_cwnd,
        (unsigned long long)bbr->diag_seq);
    expect(cruise_events.accepted > 0, "clean reports confirm at least one UDP probe step", cruise_events.accepted, 1);
    unsigned forward_queue = cruise_events.forward_queue;
    uint64_t acked = link->acked_packets;
    uint32_t hi = bbr->inflight_hi;
    CHECK(dummynet_set_direction(channels[0], DUMMYNET_BACKWARD, 175, 0, setting.kbps, 512, 0,
        "127.0.0.1", ss_get_port(&ep[0].sockets[0]->local_addr)) == 0);
    run_for(1300, 1, "cruise-delay-ack");
    unsigned forward_queue_events = cruise_events.forward_queue - forward_queue;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "CRUISE reverse delay DATA_RTT_us=%u new_acks=%llu forward_queue=%u hi=%u->%u",
        link->data_rtt_us, (unsigned long long)(link->acked_packets - acked), forward_queue_events, hi, bbr->inflight_hi);
    expect(link->acked_packets > acked && link->data_rtt_us > 250000, "reverse delay reached live DATA ACKs", link->data_rtt_us, 250000);
    expect(!forward_queue_events, "reverse delay is not a new forward queue signal", forward_queue_events, 0);
    expect(bbr->inflight_hi >= hi, "reverse delay alone preserves hi", bbr->inflight_hi, hi);
    CHECK(dummynet_set_direction(channels[0], DUMMYNET_BACKWARD, 100, 0, setting.kbps, 512, 0,
        "127.0.0.1", ss_get_port(&ep[0].sockets[0]->local_addr)) == 0);
    run_for(2400, 0, "cruise-idle");
    uint64_t idle_until = get_time_us() + 2300000;
    while (get_time_us() < idle_until) {
        poll_channels();
        if (get_time_us() - diagnostic_last_us >= diagnostic_period_us) diagnostic_snapshot("cruise-idle");
    }
    diagnostic_snapshot("cruise-idle");
    expect(link->inflight_bytes == 0 && !bbr->udp.deadline_tb, "idle sends no further probe", link->inflight_bytes, 0);
    hi = bbr->inflight_hi; acked = link->acked_packets;
    run_for(1200, 1, "cruise-resume");
    expect(bbr->inflight_hi >= hi && link->acked_packets > acked,
        "resumed traffic uses the confirmed window and advances", bbr->inflight_hi, hi);
    run_for(2500, 0, "cruise-drain");
    expect(ep[0].sent == ep[1].received, "complete delivery in UDP CRUISE", ep[1].received, ep[0].sent);
    cruise_events.model = NULL;
    teardown();
}

/* Удвоить полосу сразу после очередной отмены пробы. Измерить ожидание первой пробы и устойчивой доставки. */
static void rise_after_queue(const struct profile* path) {
    const struct bbr* b = ep[0].conn->links->bbr;
    cruise_events.model = b; cruise_events.rejected_by_queue = 0;
    uint64_t limit = get_time_us() + 20000000;
    while (!cruise_events.rejected_by_queue && get_time_us() < limit) run_for(20, 1, "await-rejected-probe");
    expect(cruise_events.rejected_by_queue > 0, "observed a queue rejection before doubling capacity", cruise_events.rejected_by_queue, 1);
    uint32_t kbps = 2 * path->kbps;
    CHECK(!dummynet_set_direction(channels[0], DUMMYNET_FORWARD, path->rtt_ms / 2, 0, kbps, 512, 0,
        "127.0.0.1", ss_get_port(&ep[1].sockets[0]->local_addr)));
    profiles[0].kbps = kbps;
    begin_measure();
    cruise_events.first_probe_tb = 0;
    uint64_t switch_tb = get_time_tb();
    uint64_t retry_at = b->udp.started_tb + (b->udp.repeat_rx_Bps ? b->udp.repeat_interval_tb : 0);
    uint64_t limit_us = 15000000 + (uint64_t)b->udp.peak_data_to_ack_us;
    unsigned consecutive = 0, reached_s = 0;
    for (unsigned s = 1; s <= 25; s++) {
        uint64_t bytes = ep[1].bytes, start = get_time_us();
        run_for(1000, 1, "rise-after-rejected-probe");
        uint64_t rate = (ep[1].bytes - bytes) * 8000 / (get_time_us() - start);
        consecutive = rate >= goodput_goal(kbps) ? consecutive + 1 : 0;
        if (!reached_s && consecutive == 2) reached_s = s;
    }
    uint64_t first_us = cruise_events.first_probe_tb >= switch_tb ? (cruise_events.first_probe_tb - switch_tb) * 100 : UINT64_MAX;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "UDP rise after queue %u->%u kbps remaining_backoff_us=%llu first_probe_us=%llu reached_s=%u",
        path->kbps, kbps, (unsigned long long)(retry_at > switch_tb ? (retry_at - switch_tb) * 100 : 0), (unsigned long long)first_us, reached_s);
    // На чистом стенде после паузы оставляем один полный оборот ACK на пригодный отчёт.
    expect(first_us <= limit_us, "first eligible probe within 15s plus one feedback round (us)", first_us, limit_us);
    expect(reached_s > 0, "two consecutive seconds above 85% of doubled DATA ceiling by 25s", reached_s, 25);
    cruise_events.model = NULL;
}

/* UDP CRUISE с одним или двумя целыми DATA в окне. Меняем полосу при той же задержке распространения
 * и при близком DATA RTT. Исходная модель задана тестом, DATA/ACK идут через сокеты. */
static void small_window_control(unsigned rtt_ms, unsigned capacity, unsigned slots, int double_capacity) {
    const struct profile path = {rtt_ms, capacity};
    low_load = 1; input_delay_tb = 30; source_period_us = 200000;
    setup(&path, 1, 1); run_for(5000, 1, "sparse"); run_for(2000, 0, "drain");
    struct ETCP_LINK* l = ep[0].conn->links;
    CHECK(!l->inflight_packets && !l->etcp->unacked_bytes && l->data_rtt_us);
    uint32_t mss = ep[0].conn->normalizer->frag_size, rtt = l->data_rtt_us;
    struct bbr* b = l->bbr;
    bbr_init(b); b->mode = BBR_PROBE_BW; b->cycle_idx = BBR_BW_PROBE_CRUISE; b->full_bw_reached = 1;
    b->probe_rtt_min_us = b->min_rtt_us = b->udp.baseline_us = rtt;
    b->line_overhead = full_data_line_bytes() - mss;
    // Ставка ниже минимума шейпера. В BDP есть место для slots целых DATA и не более половины следующей.
    b->udp.safe_rate = (uint64_t)full_data_line_bytes() * (slots * 1000000 + 500000) / rtt;
    if (b->udp.safe_rate >= BBR_UDP_MIN_BYTES_PER_SEC) b->udp.safe_rate = BBR_UDP_MIN_BYTES_PER_SEC - 1;
    b->udp.safe_cwnd = b->inflight_hi = l->bbr_model_cwnd = 20000;
    l->bbr_model_pacing = b->udp.safe_rate;
    b->bw_hi[0] = (uint64_t)b->udp.safe_rate * BW_UNIT / 1000000;
    struct bbr_udp_tx_limits limit = bbr_udp_tx_limits(b, l->bbr_model_cwnd, l->bbr_model_pacing, mss, l->etcp->max_inflight);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Small window control slots=%u capacity_kbps=%u RTT_us=%u safe_Bps=%u flight=%u MSS=%u line=%u pacer_Bps=%u",
        slots, capacity, rtt, b->udp.safe_rate, limit.flight_limit_bytes, mss, full_data_line_bytes(), limit.pacing);
    CHECK(limit.flight_limit_bytes >= slots * mss && limit.flight_limit_bytes < (slots + 1) * mss && limit.pacing == BBR_UDP_MIN_BYTES_PER_SEC);
    etcp_link_update_inflight_lim(l, limit.flight_limit_bytes); etcp_loadbalancer_set_pacing_rate(l, limit.pacing);
    if (slots == 2) { cruise_events.model = b; cruise_events.flight_recoveries = 0; }
    low_load = 0; run_for(1000, 1, "single-window-prefill");
    // Как после осушения в PROBE_RTT: первая настоящая DATA начинает новое измерение прямой задержки.
    l->forward_ref_generation = (l->forward_ref_generation + 1) & 2047; l->forward_ref_tx_us = 0;
    uint64_t recovery_queue_us = 0;
    if (slots == 2) {
        begin_measure(); run_for(60000, 1, "two-slot-recovery");
        recovery_queue_us = dummynet_get_stats(channels[0], DUMMYNET_FORWARD)->max_queue_delay_us;
        expect(cruise_events.flight_recoveries > 0, "fresh flight delivery starts paced recovery", cruise_events.flight_recoveries, 1);
        cruise_events.model = NULL;
    }
    begin_measure();
    uint64_t before = ep[1].bytes, retries = ep[0].conn->diagnostic_retries;
    run_for(9000, 1, "single-window");
    uint64_t last_bytes = ep[1].bytes, last_start = get_time_us();
    run_for(1000, 1, "single-window-last-second");
    uint64_t last_rate = (ep[1].bytes - last_bytes) * 8000 / (get_time_us() - last_start);
    uint64_t rate = (ep[1].bytes - before) * 8000 / (get_time_us() - measure_start);
    const struct dummynet_stats* channel = dummynet_get_stats(channels[0], DUMMYNET_FORWARD);
    uint64_t peak = recovery_queue_us > channel->max_queue_delay_us ? recovery_queue_us : channel->max_queue_delay_us;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Small window result slots=%u capacity_kbps=%u goodput_kbps=%llu max_queue_and_service_us=%llu retrans=%llu",
        slots, capacity, (unsigned long long)rate, (unsigned long long)peak,
        (unsigned long long)(ep[0].conn->diagnostic_retries - retries));
    expect_at(0, 0, rate >= goodput_goal(capacity), "small-window goodput >=85% DATA ceiling (kbps)", rate, goodput_goal(capacity));
    expect_at(0, 0, last_rate >= goodput_goal(capacity), "small-window final second >=85% DATA ceiling (kbps)", last_rate, goodput_goal(capacity));
    uint32_t queue_limit = (etcp_ethernet_line_bytes(l->mtu) * 8000u + capacity - 1) / capacity + rtt / 2;
    expect_at(0, 0, peak <= queue_limit, "small-window queue plus service <=half RTT plus MTU (us)", peak, queue_limit);
    if (double_capacity) rise_after_queue(&path);
    run_for(20000, 0, "drain");
    expect(ep[0].sent == ep[1].received, "complete delivery after small-window control", ep[1].received, ep[0].sent);
    teardown(); source_period_us = 10000; input_delay_tb = 0;
}

/* Увеличить полосу нагруженного пути в той же сессии. Учитываем очередь с момента переключения. */
static void short_rtt_rise(unsigned rtt_ms, unsigned jitter_ms) {
    struct profile path = {rtt_ms, 2000, jitter_ms, 0};
    low_load = 0; setup(&path, 1, 1);
    uint32_t resets = ep[0].conn->reset_count;
    run_for(5000, 1, "initial-2mbps");

    path.kbps = 8000;
    for (unsigned dir = 0; dir < 2; dir++)
        CHECK(!dummynet_set_direction(channels[0], dir, rtt_ms / 2, jitter_ms, path.kbps, 512, 0,
            "127.0.0.1", ss_get_port(&ep[1-dir].sockets[0]->local_addr)));
    profiles[0] = path;
    begin_measure();
    unsigned consecutive = 0, reached_s = 0;
    uint32_t target = goodput_goal(path.kbps);
    for (unsigned second = 1; second <= 10; second++) {
        uint64_t before = ep[1].bytes, start_us = get_time_us();
        run_for(1000, 1, "rise-to-8mbps");
        uint64_t rate = (ep[1].bytes - before) * 8000 / (get_time_us() - start_us);
        consecutive = rate >= target ? consecutive + 1 : 0;
        if (!reached_s && consecutive == 2) reached_s = second;
    }
    expect_at(0, 0, reached_s > 0, "two consecutive seconds above 85% DATA ceiling by 10s (0 means never)", reached_s, 10);
    /* Окно длиннее штатного интервала PROBE_RTT, чтобы учитывать цену осушения в установившейся скорости. */
    uint64_t before = ep[1].bytes, start_us = get_time_us();
    uint64_t start_line = forward_line_bytes(0);
    run_for(8000, 1, "final-rate");
    uint64_t wire = (forward_line_bytes(0) - start_line) * 8000 / (get_time_us() - start_us);
    expect_at(0, 0, wire >= path.kbps * 90 / 100, "bandwidth rise final line utilization >=90%", wire, path.kbps * 90 / 100);
    uint64_t rate = (ep[1].bytes - before) * 8000 / (get_time_us() - start_us);
    uint64_t queue_us = dummynet_get_stats(channels[0], DUMMYNET_FORWARD)->max_queue_delay_us;
    uint32_t queue_limit_us = (rtt_ms + 20) * 1000;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Short RTT bandwidth rise RTT_ms=%u jitter_ms=%u capacity_kbps=2000->%u "
        "reached_s=%u final_kbps=%llu max_queue_and_service_us=%llu", rtt_ms, jitter_ms, path.kbps, reached_s,
        (unsigned long long)rate, (unsigned long long)queue_us);
    expect_at(0, 0, rate >= target, "bandwidth rise final goodput >=85% DATA ceiling (kbps)", rate, target);
    expect_at(0, 0, queue_us <= queue_limit_us, "queue and service during bandwidth rise (us)", queue_us, queue_limit_us);
    measuring = 0; run_for(20000, 0, "drain");
    expect(ep[0].sent == ep[1].received, "complete ordered delivery after bandwidth rise", ep[1].received, ep[0].sent);
    expect(ep[0].conn->reset_count == resets, "same ETCP session during bandwidth rise", ep[0].conn->reset_count, resets);
    teardown();
}

static void changing_rtt(void) {
    struct profile setting = {20,8000};
    low_load = 1; setup(&setting,1,1);
    run_for(3000,1,"rtt-low"); begin_measure();
    struct ETCP_LINK* link = ep[0].conn->links;
    CHECK(link && !link->next && link->bbr);
    expect(link->bbr->min_rtt_us < 50000,"initial RTT minimum below 50ms",link->bbr->min_rtt_us,50000);
    const unsigned rtts[] = {100,20};
    const char* phases[] = {"rtt-high","rtt-low-again"};
    for (unsigned n = 0; n < 2; n++) {
        uint64_t old_acks = link->acked_packets;
        for (int dir = 0; dir < 2; dir++) CHECK(dummynet_set_direction(channels[0],dir,rtts[n]/2,0,8000,512,0,
            "127.0.0.1",ss_get_port(&ep[1-dir].sockets[0]->local_addr)) == 0);
        profiles[0].rtt_ms = rtts[n];
        run_for(1000,1,phases[n]);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RTT change target_ms=%u DATA_us=%u KA_us=%u jitter_us=%u RTO_us=%u min_us=%u "
            "ACKs=%llu->%llu stalled=%u retries=%u",
            rtts[n],link->data_rtt_us,link->rtt_last*100,link->data_jitter_us,etcp_tx_rto_us(link),link->bbr->min_rtt_us,
            (unsigned long long)old_acks,(unsigned long long)link->acked_packets,link->tx_stalled,ep[0].conn->retransmissions_count);
        expect(link->acked_packets > old_acks+5,"DATA ACK model progresses after RTT change",link->acked_packets,old_acks+6);
        expect(!link->tx_stalled,"live path recovered after RTT change",link->tx_stalled,0);
        if (!n) {
            expect(link->data_rtt_us > 50000,"DATA RTT learns the longer path",link->data_rtt_us,50001);
            run_for(11000,1,"rtt-high-aged");
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "RTT high aged: DATA_us=%u min_us=%u stamp_age_tb=%llu probe_us=%u ACKs=%llu",
                link->data_rtt_us,link->bbr->min_rtt_us,(unsigned long long)(get_time_tb()-link->bbr->min_rtt_stamp_tb),
                link->bbr->probe_rtt_min_us,(unsigned long long)link->acked_packets);
            expect(link->bbr->min_rtt_us >= 100000,"old short RTT minimum expires on the longer path",link->bbr->min_rtt_us,100000);
            expect(link->bbr->min_rtt_us < 130000,"new RTT minimum stays close to the 100ms path",link->bbr->min_rtt_us,130000);
        } else {
            expect(link->bbr->min_rtt_us < 50000,"lower RTT minimum learned within 1s",link->bbr->min_rtt_us,50000);
        }
    }
    measuring = 0; run_for(10000,0,"drain");
    expect(ep[0].sent == ep[1].received,"complete ordered delivery after RTT changes",ep[1].received,ep[0].sent);
    expect(!ep[0].conn->unacked_bytes,"no unacked DATA after RTT change drain",ep[0].conn->unacked_bytes,0);
    teardown();
}

struct wifi_disturbance {
    unsigned directions; // Бит 0 — джиттер на DATA, бит 1 — на обратном плече ACK.
    unsigned duration_ms, pulse_ms; // pulse_ms ограничивает время действия джиттера внутри второй фазы.
};

static void wifi_set_profile(const struct profile* p, unsigned directions) {
    for (unsigned dir = 0; dir < 2; dir++)
        CHECK(!dummynet_set_direction(channels[0], dir, (p->rtt_ms + dir) / 2, (directions & (1u << dir)) ? p->random_ms : 0,
            p->kbps, 512, p->loss_permille, "127.0.0.1", ss_get_port(&ep[1-dir].sockets[0]->local_addr)));
    profiles[0] = *p;
    if (!directions) profiles[0].random_ms = 0;
}

/* Одна сессия на три фазы. Уже отправленные DATA и история регулятора переживают смену профиля. */
static void wifi_trial(const struct profile settings[3], const char* const phases[3], int no_budget, int no_rto,
                       struct wifi_disturbance disturbance) {
    input_delay_tb = 30; low_load = 0; setup(&settings[0], 1, 1);
    if (no_budget) for (unsigned side = 0; side < 2; side++) ep[side].conn->links->bbr->startup_queue_budget_us = 0;
    if (no_rto) for (unsigned side = 0; side < 2; side++) ep[side].conn->links->single_path_rto_min_us = 1000000;
    uint32_t epochs[] = {ep[0].conn->reset_count, ep[1].conn->reset_count};
    run_for(WARMUP_MS, 1, "warmup");
    for (unsigned n = 0; n < 3; n++) {
        const struct profile* p = &settings[n];
        wifi_set_profile(p, n == 1 ? disturbance.directions : 3);
        if (n == 1 && trial_seed) srand(trial_seed);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "WIFI trial=%u seed=%u profile=%s one_way_ms=%u jitter_ms=0..%u loss_permille=%u BW_kbps=%u",
            diagnostic_trial, trial_seed, phases[n], p->rtt_ms / 2, p->random_ms, p->loss_permille, p->kbps);
        begin_measure(); uint64_t before = ep[1].bytes, retries = ep[0].conn->diagnostic_retries;
        unsigned duration = n == 1 ? disturbance.duration_ms : n == 0 ? 15000 : 10000;
        if (n == 1 && disturbance.pulse_ms) {
            run_for(disturbance.pulse_ms, 1, phases[n]);
            wifi_set_profile(p, 0);
            duration -= disturbance.pulse_ms;
        }
        if (n == 2) {
            run_for(duration / 2, 1, phases[n]);
            uint64_t split = get_time_us(), middle = ep[1].bytes, wire = dummynet_get_stats(channels[0], 0)->serialized_line_bytes;
            run_for(duration - duration / 2, 1, phases[n]);
            uint64_t tail = get_time_us() - split;
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "WIFI recovery first_5s_app_kbps=%llu last_5s_app_kbps=%llu last_5s_wire_kbps=%llu",
                (unsigned long long)((middle - before) * 8000 / (split - measure_start)),
                (unsigned long long)((ep[1].bytes - middle) * 8000 / tail),
                (unsigned long long)((dummynet_get_stats(channels[0], 0)->serialized_line_bytes - wire) * 8000 / tail));
        } else run_for(duration, 1, phases[n]);
        uint64_t elapsed = get_time_us() - measure_start, bytes = ep[1].bytes - before;
        uint64_t fresh_kbps = traffic[0][0].rx_unique * 8000 / elapsed;
        const struct dummynet_stats* forward = dummynet_get_stats(channels[0], 0);
        const struct dummynet_stats* backward = dummynet_get_stats(channels[0], 1);
        struct ETCP_LINK* link = ep[0].conn->links;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "WIFI result=%s goodput_kbps=%llu bytes=%llu max_gap_us=%llu max_latency_us=%llu "
            "lost=%llu/%llu retries=%llu DATA_RTT_us=%u RTO_us=%u cwnd=%u fresh_kbps=%llu app_p95_ms=%llu",
            phases[n], (unsigned long long)(bytes * 8000 / elapsed), (unsigned long long)bytes,
            (unsigned long long)ep[1].max_gap, (unsigned long long)ep[1].max_latency,
            (unsigned long long)forward->lost, (unsigned long long)backward->lost,
            (unsigned long long)(ep[0].conn->diagnostic_retries - retries), link->data_rtt_us, etcp_tx_rto_us(link),
            link->inflight_lim_bytes, (unsigned long long)fresh_kbps, (unsigned long long)percentile(&ep[1], 95));
        if (n == 1 && p->kbps * 1000ULL < 8ULL * BBR_UDP_MIN_BYTES_PER_SEC) {
            uint32_t safe = link->bbr->udp.safe_rate;
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "WIFI slow phase safe_Bps=%u applied_cwnd=%u queue_with_service_us=%llu",
                safe, link->inflight_lim_bytes, (unsigned long long)forward->max_queue_delay_us);
            expect(safe && safe < BBR_UDP_MIN_BYTES_PER_SEC, "confirmed rate below pacing floor on a sustained slow path",
                safe, BBR_UDP_MIN_BYTES_PER_SEC - 1);
        }
        expect(bytes > 0, "delivery progresses in each WIFI profile", bytes, 1);
        expect(ep[1].max_gap <= 3000000, "WIFI delivery pause <=3s with random loss/jitter", ep[1].max_gap, 3000000);
        for (unsigned side = 0; side < 2; side++) CHECK(ep[side].conn->reset_count == epochs[side]);
        if (n == 2) {
            uint64_t goal = goodput_goal(p->kbps);
            uint64_t wire = forward->serialized_line_bytes * 8000 / elapsed;
            expect(wire >= p->kbps * 90 / 100, "WIFI recovery line utilization >=90% over 10s", wire, p->kbps * 90 / 100);
            expect(bytes * 8000 / elapsed >= goal, "WIFI recovery goodput >=85% full DATA ceiling over 10s", bytes * 8000 / elapsed, goal);
            if (trial_seed) expect(fresh_kbps >= goal, "WIFI recovery fresh DATA >=85% full DATA ceiling over 10s", fresh_kbps, goal);
        }
    }
    measuring = 0; run_for(10000, 0, "drain");
    expect(ep[0].sent == ep[1].received, "complete ordered delivery after WIFI changes", ep[1].received, ep[0].sent);
    expect(!ep[0].conn->unacked_bytes && !pending_inputs, "WIFI ACK/dispatch queues drained", ep[0].conn->unacked_bytes, 0);
    teardown(); input_delay_tb = 0; wifi_jitter_budget = 0;
}

static void changing_wifi(void) {
    struct profile settings[] = {{200,8000,10,20}, {20,8000,100,20}, {20,8000,0,0}};
    const char* phases[] = {"wifi-delay100-jitter10-loss2", "wifi-delay10-jitter100-loss2", "wifi-clean-recovery"};
    const char* control = getenv("UTUN_WIFI_DIAG");
    int no_rto = control && !strcmp(control, "no-loss-no-budget-no-rto");
    int no_loss = no_rto || (control && (!strcmp(control, "no-loss") || !strcmp(control, "no-loss-no-budget") ||
        !strcmp(control, "jitter-budget-no-loss")));
    int no_budget = no_rto || (control && (!strcmp(control, "no-budget") || !strcmp(control, "no-loss-no-budget")));
    int fixed_delay = control && !strcmp(control, "fixed-delay");
    wifi_jitter_budget = control && (!strcmp(control, "jitter-budget") || !strcmp(control, "jitter-budget-no-loss"));
    if (control && !no_loss && !no_budget && !fixed_delay && !wifi_jitter_budget) {
        DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Invalid UTUN_WIFI_DIAG='%s': expected loss/budget/fixed-delay diagnostic control", control);
        CHECK(0);
    }
    if (no_loss) settings[0].loss_permille = settings[1].loss_permille = 0;
    if (fixed_delay) { settings[1].rtt_ms = 120; settings[1].random_ms = 0; }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "WIFI control=%s no_loss=%d no_startup_budget=%d fixed_delay=%d startup_jitter_budget=%d RTO_min_us=%u",
        control ? control : "baseline", no_loss, no_budget, fixed_delay, wifi_jitter_budget, no_rto ? 1000000 : 0);
    wifi_trial(settings, phases, no_budget, no_rto, (struct wifi_disturbance){3, 15000, 0});
}

/* У чистого контроля, потерь, джиттера и их сочетания одинаковые базовый RTT, нагрузка и время восстановления. */
static void wifi_jitter_matrix(unsigned rtt_ms, size_t baseline) {
    const char* phases[] = {"wifi-clean-before", "wifi-disturbance", "wifi-clean-recovery"};
    const struct profile controls[] = {{rtt_ms, 8000}, {rtt_ms, 8000, 0, 20}, {rtt_ms, 8000, 100}, {rtt_ms, 8000, 100, 20}};
    struct profile settings[] = {controls[0], controls[0], controls[0]};
    for (unsigned seed = 1; seed <= 3; seed++) {
        trial_seed = seed;
        for (unsigned n = 0; n < sizeof(controls) / sizeof(*controls); n++) {
            settings[1] = controls[n];
            wifi_trial(settings, phases, 0, 0, (struct wifi_disturbance){3, 15000, 0});
            CHECK(u_get_allocated_count() == baseline);
        }
    }
    trial_seed = 0;
}

/* Воспроизводимый профиль для сравнения решений ниже минимума pacing. RTT и seed задаются явно. */
static int wifi_arguments(const char* rtt_text, const char* seed_text, unsigned* rtt_ms, unsigned* seed_out) {
    char *end_rtt, *end_seed;
    errno = 0;
    unsigned long rtt = strtoul(rtt_text, &end_rtt, 10), seed = strtoul(seed_text, &end_seed, 10);
    if (errno || *end_rtt || *end_seed || !rtt || rtt > 200 || !seed || seed > UINT_MAX || *seed_text == '-') {
        DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "WIFI benchmark expects RTT 1..200 ms and a positive unsigned seed, got '%s' '%s'", rtt_text, seed_text);
        return 0;
    }
    *rtt_ms = (unsigned)rtt; *seed_out = (unsigned)seed;
    return 1;
}

static int wifi_floor_trial(unsigned rtt, unsigned seed, const char* name) {
    struct profile settings[] = {{rtt,8000}, {rtt,8000,100}, {rtt,8000}};
    struct wifi_disturbance disturbance = {3, 15000, 0};
    if (!strcmp(name, "DATA")) disturbance.directions = 1;
    else if (!strcmp(name, "ACK")) disturbance.directions = 2;
    else if (!strcmp(name, "mixed")) settings[1].loss_permille = 20;
    else if (!strcmp(name, "drop") || !strcmp(name, "drop-jitter")) {
        settings[1].kbps = 250; disturbance.duration_ms = 45000;
        if (!strcmp(name, "drop")) settings[1].random_ms = 0;
    } else if (!strcmp(name, "pulse") || !strcmp(name, "burst")) {
        disturbance.directions = 1; disturbance.pulse_ms = !strcmp(name, "pulse") ? 1 : 100;
    } else if (strcmp(name, "jitter")) {
        DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Unknown wifi-floor profile '%s' (DATA, ACK, mixed, jitter, drop, drop-jitter, pulse, burst)", name);
        return 0;
    }
    const char* phases[] = {"wifi-clean-before", "wifi-disturbance", "wifi-clean-recovery"};
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "WIFI floor profile=%s rtt_ms=%u seed=%u jitter_directions=%u duration_ms=%u pulse_ms=%u",
        name, rtt, seed, disturbance.directions, disturbance.duration_ms, disturbance.pulse_ms);
    trial_seed = (unsigned)seed; case_name = name; bidirectional = 0;
    wifi_trial(settings, phases, 0, 0, disturbance);
    trial_seed = 0;
    return 1;
}

enum { WIFI_BLOCK_SECONDS = 5, WIFI_SETTLE_BLOCKS = 18, WIFI_TAIL_BLOCKS = 4 };
struct wifi_rates { unsigned fresh, app; }; // Кбит/с за прошедший интервал.

static struct wifi_rates wifi_measure_interval(unsigned ms, const char* phase, unsigned index) {
    uint64_t start = get_time_us(), fresh = traffic[0][0].rx_unique, app = ep[1].bytes;
    run_for(ms, 1, phase);
    uint64_t now = get_time_us(), elapsed = now - start;
    struct wifi_rates rate = {(traffic[0][0].rx_unique - fresh) * 8000 / elapsed, (ep[1].bytes - app) * 8000 / elapsed};
    const struct ETCP_DATA_HISTORY* history = ep[1].conn->links->data_history;
    unsigned pairs = history && now >= history->report_us && now - history->report_us <= 1500000 ? history->last_pairs : 0;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "WIFI settle trial=%u phase=%s block=%u elapsed_us=%llu fresh_kbps=%u app_kbps=%u "
        "RX_jitter_us=%u RX_pairs=%u safe_Bps=%u flight_limit=%u",
        diagnostic_trial, phase, index, (unsigned long long)elapsed, rate.fresh, rate.app, pairs ? history->last_jitter_us : 0, pairs,
        ep[0].conn->links->bbr->udp.safe_rate, ep[0].conn->links->inflight_lim_bytes);
    return rate;
}

/* Четыре последних равных пятисекундных блока. Сравниваем и доставку DATA, и выдачу приложению. */
static struct wifi_rates wifi_tail_rate(const struct wifi_rates blocks[WIFI_SETTLE_BLOCKS]) {
    struct wifi_rates sum = {0};
    for (unsigned i = WIFI_SETTLE_BLOCKS - WIFI_TAIL_BLOCKS; i < WIFI_SETTLE_BLOCKS; i++) { sum.fresh += blocks[i].fresh; sum.app += blocks[i].app; }
    return (struct wifi_rates){sum.fresh / WIFI_TAIL_BLOCKS, sum.app / WIFI_TAIL_BLOCKS};
}

static unsigned wifi_reached(const struct wifi_rates blocks[WIFI_SETTLE_BLOCKS], struct wifi_rates target) {
    unsigned previous = 0;
    for (unsigned i = 0; i < WIFI_SETTLE_BLOCKS; i++) {
        unsigned ok = blocks[i].fresh >= target.fresh && blocks[i].app >= target.app;
        if (previous && ok) return (i + 1) * WIFI_BLOCK_SECONDS;
        previous = ok;
    }
    return 0;
}

/* У контроля конечное распределение задержки действует всю сессию. При переходе меняется только заданное воздействие. */
static int wifi_settle_trial(unsigned rtt, unsigned seed, const char* profile) {
    struct profile target = {rtt, 8000};
    int fixed_mean = !strncmp(profile, "mean-", 5), mixed = !strcmp(profile, "base-mixed");
    if (!strcmp(profile, "mean-small") || !strcmp(profile, "base-small")) target.random_ms = 4;
    else if (!strcmp(profile, "mean-wide")) target.random_ms = 100;
    else if (strcmp(profile, "mean-flat") && strcmp(profile, "base-flat") && !mixed) {
        DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Unknown wifi-settle profile '%s' (mean-flat, mean-small, mean-wide, base-flat, base-small, base-mixed)", profile);
        return 0;
    }
    if (fixed_mean) target.rtt_ms += 100 - target.random_ms;
    struct wifi_rates blocks[WIFI_SETTLE_BLOCKS], control = {0};
    case_name = profile; bidirectional = low_load = 0; input_delay_tb = 30; trial_seed = seed;
    for (unsigned transition = 0; transition <= 1; transition++) {
        srand(seed); setup(&target, 1, 1);
        uint32_t epochs[] = {ep[0].conn->reset_count, ep[1].conn->reset_count};
        run_for(10000, 1, "settle-warmup"); begin_measure();
        wifi_measure_interval(5000, "settle-before", 0);
        srand(seed);
        for (unsigned i = 0; i < 5; i++) {
            struct profile p = target;
            if (transition) {
                p.random_ms = mixed || !(i % 2) ? 100 : 20;
                p.rtt_ms = rtt + (fixed_mean ? 100 - p.random_ms : 0);
                p.loss_permille = mixed ? 20 : 0;
            }
            wifi_set_profile(&p, 3);
            wifi_measure_interval(3000, "settle-disturbance", i);
        }
        srand(seed); wifi_set_profile(&target, 3); begin_measure();
        for (unsigned i = 0; i < WIFI_SETTLE_BLOCKS; i++) blocks[i] = wifi_measure_interval(1000 * WIFI_BLOCK_SECONDS, "settle-plateau", i);
        struct wifi_rates tail = wifi_tail_rate(blocks);
        if (!transition) control = tail;
        struct wifi_rates relative = {(control.fresh * 95 + 99) / 100, (control.app * 95 + 99) / 100};
        unsigned recovered = wifi_reached(blocks, relative), full = wifi_reached(blocks, (struct wifi_rates){6800, 6800});
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "WIFI settled profile=%s rtt_ms=%u seed=%u transition=%u control_fresh=%u control_app=%u "
            "tail_fresh=%u tail_app=%u reached_relative_s=%u reached_6800_s=%u", profile, rtt, seed, transition, control.fresh, control.app,
            tail.fresh, tail.app, recovered, full);
        expect(tail.fresh && tail.app, "stable profile delivers fresh DATA and application traffic", tail.app, 1);
        if (transition && control.app && control.fresh) {
            expect(recovered, "two successive 5s windows reach 95% of the paired control in 90s", recovered ? recovered : 91, 90);
            expect(tail.fresh >= relative.fresh, "last 20s fresh DATA >=95% of the paired control", tail.fresh, relative.fresh);
            expect(tail.app >= relative.app, "last 20s application rate >=95% of the paired control", tail.app, relative.app);
        }
        for (unsigned side = 0; side < 2; side++) CHECK(ep[side].conn->reset_count == epochs[side]);
        measuring = 0; run_for(20000, 0, "drain");
        expect(ep[0].sent == ep[1].received, "ordered delivery after stable jitter", ep[1].received, ep[0].sent);
        expect(!ep[0].conn->unacked_bytes && !pending_inputs, "stable jitter ACK/dispatch queues drained", ep[0].conn->unacked_bytes, 0);
        teardown();
    }
    input_delay_tb = trial_seed = 0;
    return 1;
}

/* Одинаковый разброс 0..100 мс поочерёдно на обратном и прямом плече. Смотрим RX лишь на получателе DATA. */
static void wifi_directional_jitter(void) {
    struct profile path = {20, 8000};
    for (unsigned forward = 0; forward <= 1; forward++) {
        low_load = 0; setup(&path, 1, 1);
        run_for(WARMUP_MS, 1, "warmup");
        for (unsigned dir = 0; dir < 2; dir++)
            CHECK(!dummynet_set_direction(channels[0], dir, 10, dir == (forward ? 0 : 1) ? 100 : 0, path.kbps, 512, 0,
                "127.0.0.1", ss_get_port(&ep[1-dir].sockets[0]->local_addr)));
        const char* phase = forward ? "jitter-DATA" : "jitter-ACK";
        run_for(3000, 1, phase);
        uint64_t sum = 0, pairs = 0, last = 0;
        for (unsigned i = 0; i < 6; i++) {
            run_for(1000, 1, phase);
            struct ETCP_DATA_HISTORY* h = ep[1].conn->links->data_history;
            CHECK(h);
            if (h->report_us != last) {
                sum += (uint64_t)h->last_jitter_us * h->last_pairs; pairs += h->last_pairs; last = h->report_us;
            }
        }
        CHECK(pairs);
        uint64_t mean = sum / pairs;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Directional jitter phase=%s DATA_mean_us=%llu pairs=%llu",
            phase, (unsigned long long)mean, (unsigned long long)pairs);
        if (forward) expect(mean >= 10000, "DATA jitter visible at receiver (us)", mean, 10000);
        else expect(mean <= 5000, "ACK jitter keeps DATA variation small (us)", mean, 5000);
        run_for(10000, 0, "drain");
        expect(ep[0].sent == ep[1].received, "complete delivery after directional jitter", ep[1].received, ep[0].sent);
        teardown();
    }
}

struct fast_loss_result { unsigned lost; uint64_t recover_p50_us, rtos; };

static int compare_us(const void* left, const void* right) {
    uint64_t a = *(const uint64_t*)left, b = *(const uint64_t*)right;
    return (a > b) - (a < b);
}

static struct fast_loss_result fast_loss_trial(unsigned rtt, unsigned loss, unsigned seed, int dummynet, int disabled) {
    static uint64_t recover_us[FAST_LOSS_SAMPLES];
    const struct profile settings = {rtt, 32000, 0, dummynet ? loss : 0};
    fast_loss_active = 1; fast_loss_disabled = disabled;
    fast_loss_delay_us = dummynet ? 0 : rtt * 500;
    trial_seed = seed; fast_loss_permille = dummynet ? 0 : loss;
    fast_loss_gap_packets = 0;
    memset(fast_acks, 0, sizeof(fast_acks));
    fast_ack_compact = fast_ack_full = fast_ack_after_delivery = 0;
    fast_ack_wire = 0;
    srand(seed);
    setup(&settings, 1, 1); low_load = 0;
    fast_loss_start_us = get_time_us();
    uint64_t end = get_time_us() + 60000000;
    while (ep[0].conn->next_tx_id < FAST_LOSS_FIRST_SEQ - 64 && get_time_us() < end) {
        produce(0); fast_loss_poll("warmup");
    }
    CHECK(ep[0].conn->next_tx_id >= FAST_LOSS_FIRST_SEQ - 64 && ep[0].conn->next_tx_id < FAST_LOSS_FIRST_SEQ);
    begin_measure();
    uint64_t before = ep[1].bytes, rtos = ep[0].conn->diagnostic_rtos, fast = ep[0].conn->diagnostic_fast_losses;
    ep[0].conn->diagnostic_on_rto = fast_loss_timeout;
    uint64_t retries = ep[0].conn->diagnostic_retries;
    unsigned gaps = fast_loss_gap_packets;
    uint32_t last = FAST_LOSS_FIRST_SEQ + FAST_LOSS_SAMPLES - 1;
    while (ep[0].conn->next_tx_id <= last && get_time_us() < end) {
        produce(0); fast_loss_poll("loss-measure");
    }
    CHECK(ep[0].conn->next_tx_id > last);
    end = get_time_us() + 10000000;
    while ((ep[0].sent != ep[1].received || ep[0].conn->unacked_bytes || ep[0].conn->active_attempts || pending_inputs) && get_time_us() < end)
        fast_loss_poll("drain");
    uint64_t duration = ep[1].last_delivery - measure_start;
    CHECK(duration && ep[0].sent == ep[1].received && !ep[0].conn->unacked_bytes && !ep[0].conn->active_attempts);
    CHECK(!ep[0].conn->reset_count && !ep[1].conn->reset_count);
    ep[0].conn->diagnostic_on_rto = NULL;
    unsigned arrived = 0, queued = 0, returning = 0, by_hold = 0, copied = 0, hold_max = 0;
    unsigned lost = 0, early_retry = 0, early_receive = 0;
    for (uint32_t seq = FAST_LOSS_FIRST_SEQ; seq <= last; seq++) {
        const struct trace* trace = &traces[0][seq];
        CHECK(trace->first_tx && trace->first_rx >= trace->first_tx);
        const struct fast_ack_trace* ack = &fast_acks[seq - FAST_LOSS_FIRST_SEQ];
        if (ack->hold_us > hold_max) hold_max = ack->hold_us;
        if (trace->first_rx_number == trace->first_number) {
            if (ack->timeout && trace->first_rx <= ack->timeout) {
                arrived++;
                if (!ack->sent || ack->sent > ack->timeout) queued++;
                else if (ack->arrived > ack->timeout) returning++;
                // Был бы ответ своевременным при том же пути без удержания на приёмнике?
                if (ack->arrived > ack->timeout && ack->arrived-ack->timeout <= ack->hold_us) by_hold++;
                if (trace->first_retry_tx && trace->first_retry_tx >= ack->timeout) copied++;
            }
            continue;
        }
        CHECK(dummynet || fast_loss_drop(seq, 1));
        recover_us[lost++] = trace->first_rx - trace->first_tx;
        uint64_t deadline = trace->first_tx + trace->first_rto_us;
        early_retry += trace->first_retry_tx && trace->first_retry_tx < deadline;
        early_receive += trace->first_rx < deadline;
    }
    qsort(recover_us, lost, sizeof(*recover_us), compare_us);
    uint64_t p50 = lost ? recover_us[(lost - 1) / 2] : 0, p95 = lost ? recover_us[(95 * lost + 99) / 100 - 1] : 0;
    rtos = ep[0].conn->diagnostic_rtos - rtos;
    fast = ep[0].conn->diagnostic_fast_losses - fast;
    gaps = fast_loss_gap_packets - gaps;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAST_LOSS source=%s mode=%s rtt_ms=%u loss_permille=%u seed=%u DATA=%u lost=%u "
        "early_retry=%u early_receive=%u recover_p50_us=%llu recover_p95_us=%llu RTO=%llu fast=%llu GAP=%u retries=%llu "
        "app_p95_ms=%llu goodput_kbps=%llu reorder=%u/%u",
        dummynet ? "bidirectional" : "paired-DATA", disabled ? "RTO" : "GAP", rtt, loss, seed, FAST_LOSS_SAMPLES, lost,
        early_retry, early_receive, (unsigned long long)p50, (unsigned long long)p95, (unsigned long long)rtos,
        (unsigned long long)fast, gaps, (unsigned long long)(ep[0].conn->diagnostic_retries - retries),
        (unsigned long long)percentile(&ep[1], 95), (unsigned long long)((ep[1].bytes - before) * 8000 / duration),
        ep[1].conn->links->rx_order.reordered, ep[1].conn->links->rx_order.samples);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "FAST_ACK mode=%s rtt_ms=%u loss_permille=%u seed=%u compact=%u full=%u wire_B=%llu "
        "max_hold_us=%u rto_after_logical=%u original_rx_before_rto=%u ack_queued=%u ack_returning=%u late_by_hold=%u retried=%u",
        disabled ? "RTO" : "GAP", rtt, loss, seed, fast_ack_compact, fast_ack_full, (unsigned long long)fast_ack_wire,
        hold_max, fast_ack_after_delivery, arrived, queued, returning, by_hold, copied);
    if (!loss) CHECK(!lost && !gaps && !fast);
    if (loss && !dummynet) CHECK(lost);
    if (disabled) CHECK(!gaps && !fast);
    CHECK(!pending_inputs);
    teardown(); fast_loss_disabled = fast_loss_active = 0; fast_loss_delay_us = trial_seed = 0;
    return (struct fast_loss_result){lost, p50, rtos};
}

static void fast_loss_matrix(int ack_only) {
    const unsigned rtts[] = {20, 100}, losses[] = {2, 5, 10};
    for (unsigned r = 0; r < sizeof(rtts) / sizeof(rtts[0]); r++) {
        for (unsigned l = 0; l < sizeof(losses) / sizeof(losses[0]); l++) {
            if (ack_only && (rtts[r] != 100 || losses[l] != 10)) continue;
            uint64_t rtos = 0, fast_rtos = 0, recovery = 0, fast_recovery = 0;
            for (unsigned seed = 1; seed <= 3; seed++) {
                struct fast_loss_result baseline = fast_loss_trial(rtts[r], losses[l], seed, 0, 1);
                struct fast_loss_result enabled = fast_loss_trial(rtts[r], losses[l], seed, 0, 0);
                CHECK(baseline.lost == enabled.lost);
                rtos += baseline.rtos; fast_rtos += enabled.rtos;
                recovery += baseline.recover_p50_us; fast_recovery += enabled.recover_p50_us;
            }
            char requirement[128];
            snprintf(requirement, sizeof(requirement), "RTT %ums loss %u/1000: GAP lowers sum of paired recovery p50 (us)", rtts[r], losses[l]);
            expect(fast_recovery < recovery, requirement, fast_recovery, recovery);
            snprintf(requirement, sizeof(requirement), "RTT %ums loss %u/1000: GAP lowers RTO count across seeds", rtts[r], losses[l]);
            expect(fast_rtos < rtos, requirement, fast_rtos, rtos);
        }
    }
    if (ack_only) return;
    fast_loss_trial(20, 0, 1, 0, 0);
    fast_loss_trial(100, 5, 1, 1, 1);
    fast_loss_trial(100, 5, 1, 1, 0);
}

static void latency_profile_trial(enum latency_mode mode) {
    struct latency_profile profile = {0};
    const struct profile settings = {2 * LATENCY_ONE_WAY_US / 1000, LATENCY_LINK_KBPS, 0, LATENCY_LOSS_PERMILLE};
    latency_profile = &profile;
    fast_loss_delay_us = LATENCY_ONE_WAY_US; fast_loss_disabled = mode == LATENCY_RTO;
    gap_repeats_disabled = mode != LATENCY_GAP_REPEAT;
    setup(&settings, 1, 1); low_load = 0;
    begin_measure(); profile.source_start_us = get_time_us();
    uint64_t start = profile.source_start_us + UINT64_C(1000000), end = start + LATENCY_SECONDS * UINT64_C(1000000);
    while (get_time_us() < start) { produce(0); fast_loss_poll("warmup"); }
    uint64_t before_rto = ep[0].conn->diagnostic_rtos, before_fast = ep[0].conn->diagnostic_fast_losses;
    profile.measuring = 1;
    while (get_time_us() < end) { produce(0); fast_loss_poll("latency-measure"); }
    if (ep[0].sent != LATENCY_WARMUP_PACKETS + LATENCY_SAMPLE_PACKETS)
        DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Latency source missed deadline mode=%u sent=%u expected=%u app_queue=%d outstanding=%u late_us=%llu",
            (unsigned)mode, ep[0].sent, LATENCY_WARMUP_PACKETS + LATENCY_SAMPLE_PACKETS, ep[0].conn->send_input_q->count,
            ep[0].sent-ep[1].received, (unsigned long long)(get_time_us()-end));
    CHECK(ep[0].sent == LATENCY_WARMUP_PACKETS + LATENCY_SAMPLE_PACKETS);
    end += 2000000;
    while ((ep[0].sent != ep[1].received || ep[0].conn->unacked_bytes || ep[0].conn->active_attempts || pending_inputs) && get_time_us() < end)
        fast_loss_poll("drain");
    const struct endpoint* receiver = &ep[1];
    CHECK(receiver->received == ep[0].sent && receiver->samples == LATENCY_SAMPLE_PACKETS && !pending_inputs);
    CHECK(!ep[0].conn->unacked_bytes && !ep[0].conn->active_attempts && !ep[0].conn->reset_count && !ep[1].conn->reset_count);
    const char* name = mode == LATENCY_RTO ? "RTO" : mode == LATENCY_GAP ? "GAP" : "GAP-repeat";
    if (mode == LATENCY_RTO) CHECK(!profile.gap_packets);
    if (mode == LATENCY_GAP_REPEAT) CHECK(profile.repeat_packets);
    else CHECK(!profile.repeat_packets);
    printf("LATENCY mode=%s seconds=%u packets=%llu packet_bytes=%zu source_bps=%u link_kbps=%u delay_us=%u loss_permille=%u "
           "p50_ms=%llu p95_ms=%llu p99_ms=%llu max_us=%llu RTO=%llu fast=%llu loss_data=%u/%u loss_ack=%u/%u reorder=%u/%u "
           "gap_packets=%u gap_bytes=%u repeat_packets=%u repeat_bytes=%u\n",
        name, LATENCY_SECONDS, (unsigned long long)receiver->samples, sizeof(struct message), LATENCY_SOURCE_BPS,
        LATENCY_LINK_KBPS, LATENCY_ONE_WAY_US, LATENCY_LOSS_PERMILLE, (unsigned long long)percentile(receiver, 50),
        (unsigned long long)percentile(receiver, 95), (unsigned long long)percentile(receiver, 99), (unsigned long long)receiver->max_latency,
        (unsigned long long)(ep[0].conn->diagnostic_rtos - before_rto), (unsigned long long)(ep[0].conn->diagnostic_fast_losses - before_fast),
        profile.dropped[1], profile.frames[1], profile.dropped[0], profile.frames[0],
        receiver->conn->links->rx_order.reordered, receiver->conn->links->rx_order.samples,
        profile.gap_packets, profile.gap_bytes, profile.repeat_packets, profile.repeat_bytes);
    for (unsigned ms = 0; ms < sizeof(receiver->latency_hist) / sizeof(receiver->latency_hist[0]); ms++)
        if (receiver->latency_hist[ms])
            printf("LATENCY_BIN mode=%s ms=%u packets=%llu\n", name, ms, (unsigned long long)receiver->latency_hist[ms]);
    teardown(); latency_profile = NULL;
    fast_loss_delay_us = 0; fast_loss_disabled = 0; gap_repeats_disabled = 0;
}

/* 60 кадров/с по 12..28 КиБ. С одной последовательностью повторяем проверку с пассивными пробами и без. */
static void video_trial(unsigned seed) {
    struct profile path = {2, 60000, 0, 0};
    if (video_bimodal) path = (struct profile){40, 60000, 3, 0};
    trial_seed = video_seed = seed; video_frames = video_due = video_probes = 0;
    video_gentle = video_deeper = video_confirmed = 0;
    memset(&video_delivery, 0, sizeof(video_delivery));
    video_wire_ready[0] = video_wire_ready[1] = 0;
    fast_loss_delay_us = video_bimodal ? 0 : 600;
    setup(&path, 1, 1);
    begin_measure();
    run_for(VIDEO_SECONDS * 1000, 1, "video");
    // Активная проба на границе замера может оставить часть последних кадров ещё у источника.
    if (video_frames < VIDEO_SECONDS * VIDEO_FPS || ep[0].sent < video_due) run_for(500, 1, "video-tail");
    run_for(2000, 0, "drain");
    unsigned skips = ep[0].conn->links->bbr->passive.skipped;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Video PROBE_RTT seed=%u jitter_us=%u forced=%d active=%u gentle=%u deeper=%u confirmed=%u",
        seed, video_jitter_us, rtt_baseline, video_probes, video_gentle, video_deeper, video_confirmed);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Video RTT seed=%u frames=%u messages=%u probes=%u skipped=%u p95_ms=%llu p99_ms=%llu max_us=%llu max_gap_us=%llu",
        seed, video_frames, ep[0].sent, video_probes, skips, (unsigned long long)percentile(&ep[1], 95), (unsigned long long)percentile(&ep[1], 99),
        (unsigned long long)ep[1].max_latency, (unsigned long long)ep[1].max_gap);
    if (video_bimodal) {
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Video bimodal seed=%u RTT_ms=40/70 jitter_us=%u packets=%u/%u reordered=%u delivered=%u/%u "
            "samples=%u/%u min_us=%u/%u max_base_after_5s_us=%u RTO=%llu retries=%llu", seed, video_jitter_us,
            video_delivery.packets[0], video_delivery.packets[1], video_delivery.reordered, video_delivery.received, video_frames,
            video_delivery.samples[0], video_delivery.samples[1], video_delivery.min_us[0], video_delivery.min_us[1],
            video_delivery.max_base_us, (unsigned long long)ep[0].conn->diagnostic_rtos, (unsigned long long)traffic[0][0].retries);
        CHECK(video_delivery.reordered && video_delivery.packets[0] && video_delivery.packets[1]);
        CHECK(video_delivery.samples[0] > video_due / 4 && video_delivery.samples[1] > video_due / 4);
        expect(video_delivery.max_base_us && video_delivery.max_base_us < 55000,
            "minRTT stays on the fast branch after warmup", video_delivery.max_base_us, 55000);
        CHECK(!ep[0].conn->unacked_bytes);
        CHECK(!dummynet_get_stats(channels[0], DUMMYNET_FORWARD)->dropped && !dummynet_get_stats(channels[0], DUMMYNET_BACKWARD)->dropped);
        expect(ep[0].conn->diagnostic_rtos < video_due / 100, "RTO below 1% on a lossless link", ep[0].conn->diagnostic_rtos, video_due / 100);
    }
    CHECK(video_frames == VIDEO_SECONDS * VIDEO_FPS && video_delivery.received == video_frames);
    CHECK(ep[0].sent == video_due && ep[1].received == video_due);
    qsort(video_delivery.delay_us, video_frames, sizeof(uint64_t), compare_us);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Video delivery seed=%u complete=%u p99_us=%llu max_us=%llu max_step_us=%llu gaps_over_30ms=%u "
        "jitter_us=%u min_rtt_us=%u",
        seed, video_frames, (unsigned long long)video_delivery.delay_us[(video_frames*99+99)/100-1],
        (unsigned long long)video_delivery.delay_us[video_frames-1], (unsigned long long)video_delivery.max_step_us, video_delivery.gaps,
        video_jitter_us, ep[0].conn->links->bbr->min_rtt_us);
    if (rtt_baseline) CHECK(!skips);
    if (!video_bimodal && video_jitter_us && !video_realtime) CHECK(rtt_baseline ? video_confirmed > 0 : skips > 0);
    teardown(); trial_seed = video_seed = fast_loss_delay_us = 0;
}

/* RTT по межрегиональным измерениям, скорость и нарушения задаются независимо (doc/etcp_bbr_validation.md). */
enum internet_change { STEADY, RISE, DETOUR, FALL, BURST, DUPLEX, HANDOVER, REVERSE_LOSS, RECOVERY, RS_RETURN, RS_AUTO, RS_BURST,
    LOAD_STEP, RATE_STEP, RTT_STEP, REVERSE_STEP, JITTER_STEP, RAMP_STEP };
struct internet_path {
    const char* name;
    unsigned rtt, forward, reverse, jitter;
    enum internet_change change;
};

static const struct internet_path internet_paths[] = {
    {"rs-steady",80,8000,8000,0,STEADY}, {"rs-rise",80,2000,8000,0,RISE},
    {"london-ny",70,8000,8000,0,STEADY}, {"pacific",112,8000,8000,0,STEADY},
    {"ack-loss",85,8000,8000,0,REVERSE_LOSS}, {"rs-recovery",85,8000,8000,0,RECOVERY},
    {"rs-return64",85,8000,8000,0,RS_RETURN}, {"rs-return128",85,8000,8000,0,RS_RETURN},
    {"rs-auto",85,8000,8000,0,RS_AUTO}, {"rs-slow",85,2000,8000,0,RS_AUTO},
    {"plain-slow",85,2000,8000,0,STEADY},
    {"rs-load-step",85,2000,8000,0,LOAD_STEP}, {"plain-load-step",85,2000,8000,0,LOAD_STEP},
    {"rs-rate-step",85,8000,8000,0,RATE_STEP}, {"plain-rate-step",85,8000,8000,0,RATE_STEP},
    {"rs-detour-step",85,8000,8000,0,RTT_STEP}, {"rs-reverse-step",85,8000,8000,0,REVERSE_STEP},
    {"rs-jitter-step",85,8000,8000,0,JITTER_STEP},
    {"rs-ramp-step",85,8000,8000,0,RAMP_STEP}, {"rs-rate-jitter",85,8000,8000,12,RATE_STEP},
    {"rs-burst",85,8000,8000,0,RS_BURST}, {"rs-far",265,8000,8000,30,RS_AUTO},
    {"uk",11,8000,8000,0,STEADY}, {"atlantic",85,8000,8000,0,STEADY}, {"india",140,8000,8000,0,STEADY},
    {"japan",233,8000,8000,0,STEADY}, {"australia",265,8000,8000,0,STEADY},
    {"reverse-800",85,8000,800,0,STEADY}, {"reverse-1600",85,8000,1600,0,STEADY},
    {"long-800",265,8000,800,30,STEADY}, {"long-1600",265,8000,1600,30,STEADY}, {"long-8000",265,8000,8000,30,STEADY},
    {"reverse-busy",85,8000,1000,0,DUPLEX}, {"detour",140,8000,8000,0,DETOUR},
    {"capacity",85,8000,8000,0,FALL}, {"burst",85,8000,8000,0,BURST}, {"handover",85,8000,8000,0,HANDOVER},
    {"jitter",85,8000,8000,30,STEADY}, {"slow-256",40,256,256,0,STEADY}, {"slow-512",40,512,512,0,STEADY},
    {"slow-1000",40,1000,1000,0,STEADY}, {"slow-2000",40,2000,2000,0,STEADY}, {"control",40,8000,8000,0,STEADY}
};

static void internet_configure(unsigned rtt, unsigned kbps, unsigned loss) {
    CHECK(kbps <= 10ULL*internet_reverse && internet_reverse <= 10ULL*kbps);
    profiles[0].rtt_ms = rtt; profiles[0].kbps = kbps; profiles[0].loss_permille = loss;
    for (unsigned dir = 0; dir < 2; dir++)
        CHECK(!dummynet_set_direction(channels[0], dir, (rtt + dir)/2, profiles[0].random_ms, dir ? internet_reverse : kbps,
            512, dir ? reverse_loss : loss, "127.0.0.1", ss_get_port(&ep[1-dir].sockets[0]->local_addr)));
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet %s RTT_ms=%u jitter_ms=0..%u kbps=%u/%u loss_pm=%u/%u",
        case_name, rtt, profiles[0].random_ms, kbps, internet_reverse, loss, reverse_loss);
}

// Рост времени распространения при свободном шейпере. ACK возвращаются без смены маршрута.
static uint32_t internet_ramp_delay(struct dummynet* dn, int direction) {
    CHECK(dn == channels[0]);
    unsigned rtt = profiles[0].rtt_ms;
    if (direction != DUMMYNET_FORWARD) return (rtt + 1) / 2;
    uint64_t extra = (get_time_us() - measure_start) / 10000;
    return rtt / 2 + (extra < 120 ? (unsigned)extra : 120);
}

static unsigned read_number(const char* arg, unsigned limit) {
    char* end = NULL; errno = 0;
    unsigned long n = strtoul(arg, &end, 10);
    CHECK(!errno && end != arg && !*end && n <= limit);
    return (unsigned)n;
}

// Матрица из tools/etcp_bbr/requirements.py. Времена в CSV относительно начала передачи.
struct network_stage {
    unsigned phase, ms, rtt, rate, reverse, jitter, loss, reverse_loss, second, second_jitter, second_loss, outage;
};

static void delivery_report(const struct ETCP_LINK* link, uint64_t sent_us, unsigned k, unsigned r, unsigned failed) {
    if (link->etcp != ep[0].conn) return;
    unsigned path = ss_get_port(&link->remote_addr) != path_port(0, 0);
    CHECK(fprintf(delivery_file, "rs,%llu,%llu,%u,%u,%u,%u\n", (unsigned long long)(sent_us - started),
        (unsigned long long)(get_time_us() - started), k, r, failed, path) > 0);
}

// Снять фактическое разрешение RS из текущего ядра без округления времени эмулятором.
static void report_rs_thresholds(void) {
    const unsigned rtt[] = {7999, 8000, 8001, 10000, 12000, 15000};
    for (unsigned i = 0; i < sizeof(rtt)/sizeof(rtt[0]); i++) {
        unsigned limit = etcp_rs_parity_limit(rtt[i], etcp_rs_stream_default(), 64);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network RS threshold rtt_us=%u cap_pm=%u max_r64=%u",
            rtt[i], etcp_rs_redundancy_per_mille(rtt[i]), limit);
    }
}

// Внутри одного UDP-линка сеть распределяет датаграммы по двум маршрутам. ACK идут 25 мс.
static unsigned route_packets[2];
static uint32_t route_delay(struct dummynet* dn, int direction) {
    CHECK(dn == channels[0]);
    if (direction == DUMMYNET_BACKWARD) return 25;
    uint64_t key = ((uint64_t)trial_seed << 32) + route_packets[0] + route_packets[1];
    unsigned slow = loss_roll(key) < 500;
    route_packets[slow]++;
    return slow ? 55 : 25;
}

// Для одиночной потери выбираем оригинал среди фактически отправленных, ещё не принятых DATA.
static void recovery_stage(unsigned fault) {
    struct ETCP_CONN* conn = ep[0].conn;
    unsigned prev = recovery_log.fault;
    uint32_t till = conn->rx_ack_till, end = conn->next_tx_id-1;
    CHECK(end < trace_limit && !recovery_log.drop_seq);
    while (end > till && !traces[0][end].first_tx) end--;
    if (fault != NET_RUN) {
        CHECK(prev == NET_RUN);
        recovery_event("pause", till, end, fault);
        if (fault == NET_SINGLE) {
            CHECK(!ep[0].sent && !conn->unacked_bytes);
            recovery_log.drop_seq = conn->next_tx_id;
            low_load = 1;
        }
    } else if (prev != NET_RUN) {
        recovery_event("resume", till, end, prev);
        if (prev >= NET_FIRST && prev <= NET_LAST) {
            unsigned pending = 0;
            for (uint32_t seq = till+1; seq <= end; seq++)
                if (traces[0][seq].first_tx && !traces[0][seq].first_rx) pending++;
            CHECK(pending >= 3);
            unsigned skip = prev == NET_FIRST ? 0 : prev == NET_MIDDLE ? pending/2 : pending-1;
            for (uint32_t seq = till+1; seq <= end; seq++) {
                if (!traces[0][seq].first_tx || traces[0][seq].first_rx) continue;
                if (!skip) { recovery_log.drop_seq = seq; break; }
                skip--;
            }
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Recovery resume fault=%u till=%u through=%u drop_seq=%u", prev, till, end, recovery_log.drop_seq);
    }
    recovery_log.fault = fault;
}

static void stage_apply(const struct network_stage* s, unsigned queue_limit) {
    reverse_loss = s->reverse_loss;
    for (unsigned p = 0; p < path_count; p++) {
        struct profile* t = &profiles[p];
        *t = p ? (struct profile){80, s->second, s->second_jitter, s->second_loss}
               : (struct profile){s->rtt, s->rate, s->jitter, s->loss};
        CHECK(t->kbps && s->reverse);
        for (unsigned dir = 0; dir < 2; dir++) {
            unsigned rate = dir && path_count == 1 ? s->reverse : t->kbps;
            CHECK(!dummynet_set_direction(channels[p], dir, (t->rtt_ms + dir)/2, t->random_ms, rate,
                queue_limit, dir ? s->reverse_loss : t->loss_permille, "127.0.0.1", ss_get_port(&ep[1-dir].sockets[p]->local_addr)));
            enum dummynet_mode mode = DUMMYNET_RUN;
            if (s->outage == NET_HOLD || (s->outage >= NET_FIRST && s->outage <= NET_LAST) ||
                (s->outage == NET_HOLD_DATA && dir == DUMMYNET_FORWARD) ||
                (s->outage == NET_HOLD_ACK && dir == DUMMYNET_BACKWARD)) mode = DUMMYNET_HOLD;
            if (s->outage == NET_DROP && p == path_count-1) mode = DUMMYNET_DROP;
            CHECK(!dummynet_set_mode(channels[p], dir, mode));
        }
    }
    internet_reverse = path_count == 1 ? s->reverse : 0;
    DEBUG_TRACE(DEBUG_CATEGORY_DEBUG, "Network stage=%u ms=%u rtt=%u rate=%u reverse=%u loss=%u outage=%u",
        s->phase, s->ms, s->rtt, s->rate, s->reverse, s->loss, s->outage);
}

static void network_trial(const char* name, unsigned seed, const char* schedule) {
    static const char* phases[] = {"steady", "base", "changed", "restored", "slow", "rise", "high", "fall", "middle", "lower", "low", "recover"};
    static struct network_stage stages[1024]; // Два периода по 12 с с шагом 25 мс и ровные участки.
    unsigned count, mode, source, split, wifi, burst, reverse_stream, cold, queue_limit;
    FILE* f = fopen(schedule, "r");
    CHECK(f && seed && diagnostic_period_us == 25000);
    CHECK(fscanf(f, "%u%u%u%u%u%u%u%u%u%u", &count, &mode, &source, &split, &wifi, &burst,
        &reverse_stream, &feed_limit, &cold, &queue_limit) == 10);
    CHECK(queue_limit && queue_limit <= 4096);
    CHECK(cold <= 1 && (!cold || !mode));
    mixed_messages = getenv("UTUN_MULTIPATH_MIXED") != NULL;
    CHECK(!mixed_messages || (!mode && cold && !reverse_stream));
    if (mixed_messages) DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network mixed message sizes=96,1024,192,768,384,1024,512,960");
    CHECK(feed_limit && feed_limit <= 512 && (!mode || feed_limit == 4));
    // Для проверки самого регулятора Low Latency разрешаем полную подачу без расписания кадров.
    CHECK(count && count <= sizeof(stages)/sizeof(stages[0]) && mode <= 2 && (mode || !source) && split <= 2 && wifi <= 4);
    const char* recovery_path = getenv("UTUN_MULTIPATH_RECOVERY");
    uint64_t work = 0;
    unsigned duration_ms = WARMUP_MS + 15000; // Включая дренаж после расписания.
    for (unsigned i = 0; i < count; i++) {
        struct network_stage* s = &stages[i];
        CHECK(fscanf(f, "%u%u%u%u%u%u%u%u%u%u%u%u", &s->phase, &s->ms, &s->rtt, &s->rate, &s->reverse,
            &s->jitter, &s->loss, &s->reverse_loss, &s->second, &s->second_jitter, &s->second_loss, &s->outage) == 12);
        CHECK(s->phase < sizeof(phases)/sizeof(phases[0]) && s->ms && s->ms <= 90000 && !!s->second == !!stages[0].second);
        CHECK(recovery_path ? s->outage <= NET_SINGLE :
            s->outage <= NET_DROP || s->outage == NET_HOLD_DATA || s->outage == NET_HOLD_ACK);
        if (s->outage == NET_SINGLE) CHECK(cold && count == 1);
        duration_ms += s->ms;
        work += (uint64_t)(source ? source : s->rate+s->second) * (s->ms + (i ? 0 : WARMUP_MS));
    }
    CHECK(!fclose(f));
    const char* file = getenv("UTUN_MULTIPATH_DELIVERY");
    CHECK(file && (delivery_file = fopen(file, "w")));
    CHECK(fputs("kind,start_us,end_us,k,r,failed,path\n", delivery_file) != EOF);
    // На гигабите прежний предел 131072 фрагмента исчерпывался за секунду.
    CHECK(work / 6000 < 5000000);
    trace_limit = TRACE_COUNT + work / (mixed_messages ? 3000 : 6000);
    traces[0] = u_calloc(trace_limit, sizeof(struct trace)); CHECK(traces[0]);
    case_name = name; trial_seed = seed; internet_source_kbps = source; adaptive_rs = !!mode;
    bidirectional = !!reverse_stream; series_reverse_kbps = reverse_stream;
    struct profile paths[] = {{stages[0].rtt, stages[0].rate, 0, 0}, {80, stages[0].second, 0, 0}};
    unsigned links = stages[0].second ? 2 : 1;
    // Перенос тысяч срезов внутри poll даёт ложную паузу в обе стороны. На границах фаз есть внеочередные срезы.
    if (diagnostic_file) {
        CHECK(!diagnostic_rows);
        diagnostic_capacity = 2*links*(duration_ms*1000ULL/diagnostic_period_us + count + 2);
        diagnostic_rows = u_calloc(diagnostic_capacity, sizeof(*diagnostic_rows));
        CHECK(diagnostic_rows);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network diagnostics reserved rows=%u duration_ms=%u paths=%u", diagnostic_capacity, duration_ms, links);
    }
    setup(paths, links, (1u << links)-1);
    const char* detail_path = getenv("UTUN_MULTIPATH_CAUSES");
    if (recovery_path || detail_path) {
#ifdef ETCP_ADAPTIVE_TEST
        CHECK(!recovery_path || (!detail_path && !mode && !wifi && !burst && !reverse_stream));
        CHECK(strncmp(name, "8.5", 3));
        recovery_log.detail = detail_path != NULL;
        const char* log_path = detail_path ? detail_path : recovery_path;
        recovery_log.file = fopen(log_path, "w");
        CHECK(recovery_log.file);
        CHECK(fputs("us,event,id,serial,value\n", recovery_log.file) != EOF);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "ETCP delivery events file=%s queues=%u", log_path, recovery_log.detail);
        recovery_event("start", ep[0].conn->rx_ack_till, 0, ep[0].conn->ack_packets_count);
        ep[0].conn->diagnostic_on_rto = recovery_rto;
#else
        DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Delivery events require the adaptive test bench");
        exit(1);
#endif
    }
    srand(seed);
    if (split == 1) {
        CHECK(links == 2);
        for (struct ETCP_LINK* l = ep[0].conn->links; l; l = l->next)
            for (unsigned p = 0; p < 2; p++) if (ss_get_port(&l->remote_addr) == path_port(0, p)) split_links[p] = l;
        CHECK(split_links[0] && split_links[1]);
    } else if (split == 2) dummynet_set_delay_sampler(channels[0], route_delay);
#ifdef ETCP_ADAPTIVE_TEST
    const char* model = getenv("UTUN_MULTIPATH_PROBE_MODEL");
    if (!model) model = "auto";
    const char* names[] = {"auto", "step", "ramp", "brake", "forecast"};
    unsigned n = 0;
    while (n < sizeof(names)/sizeof(names[0]) && strcmp(names[n], model)) n++;
    CHECK(n < sizeof(names)/sizeof(names[0]));
    for (struct ETCP_LINK* link = ep[0].conn->links; link; link = link->next) {
        CHECK(link->adaptive);
        link->adaptive->model = (enum adaptive_model)n;
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive probe model=%s", model);
    DEBUG_INFO(DEBUG_CATEGORY_ETCP, "Adaptive sender policy=%s", mode ? "low-latency" : "high-speed");
#endif
    if (mode) {
        report_rs_thresholds();
        etcp_rs_set_stream_limits(ep[0].conn, etcp_rs_stream_default());
        source_load.feedback = mode == 1 ? 3 : 1;
        source_load.enabled = mode == 1 && source;
        if (!source) DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network saturated Low Latency sender, RS enabled=%u", mode == 1);
        if (mode == 2) etcp_rs_set_budget(ep[0].conn, (struct etcp_rs_budget){.limited=1});
    }
#ifdef ETCP_ADAPTIVE_TEST
    for (struct ETCP_LINK* link = ep[0].conn->links; link; link = link->next)
        CHECK(link->adaptive->policy == (mode ? ADAPTIVE_LATENCY : ADAPTIVE_SPEED));
#endif
    etcp_rs_test_report = delivery_report;
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network case=%s seed=%u mode=%u source_kbps=%u fps=%u split=%u paths=%u wifi=%u burst=%u reverse_kbps=%u",
        name, seed, mode, source, source ? DELIVERY_FPS : 0, split, links, wifi, burst, reverse_stream);
    stage_apply(&stages[0], queue_limit);
    if (stages[0].outage == NET_SINGLE) run_for(2000, 0, "warmup");
    else if (cold) DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network cold start, no application traffic before measurement");
    else if (getenv("UTUN_MULTIPATH_PERIODIC")) {
        CHECK(!mode && !reverse_stream);
        low_load = 1;
        source_period_us = 20000;
        run_for(WARMUP_MS, 1, "warmup");
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network periodic warmup period_us=%u sent=%u received=%u, starting bulk",
            source_period_us, ep[0].sent, ep[1].received);
        CHECK(ep[1].received);
        low_load = 0;
        source_period_us = 10000;
    } else run_for(WARMUP_MS, 1, "warmup");
    if (wifi) {
        const struct dummynet_freeze_spec specs[] = {{0,0}, {2,5}, {8,15}, {10,30}, {8,15}, {0.5,200}};
        CHECK(!dummynet_set_microfreezes(channels[0], &specs[wifi], wifi == 4 ? 2 : 1, seed));
    }
    begin_measure();
    series_burst = burst;
    ack_bursts = series_remaining = series_ordinal = series_dropped = 0;
    route_packets[0] = route_packets[1] = 0;
    uint64_t initial = ep[1].bytes;
    unsigned first[2] = {path_fresh[0], path_fresh[1]};
    memset(&thaw, 0, sizeof(thaw));
    uint64_t deadline = measure_start;
    uint64_t generation = ep[0].conn->links->diagnostic_id;
    uint32_t epoch = ep[0].conn->links->timeline.epoch;
    for (unsigned i = 0; i < count; i++) {
        const struct network_stage* s = &stages[i];
        if (recovery_path) recovery_stage(s->outage);
        if (i && stages[i-1].outage && !s->outage && !strncmp(name, "8.5", 3)) {
            // Очередь приложения может содержать уже пронумерованные, но ещё не отправленные DATA.
            CHECK(links == 1 && !thaw.start);
            thaw.from = thaw.seen = ep[0].conn->rx_ack_till;
            thaw.through = ep[0].conn->next_tx_id-1;
            CHECK(thaw.through < trace_limit);
            while (thaw.through > thaw.from && !traces[0][thaw.through].first_tx) thaw.through--;
            thaw.serial = ep[0].conn->links->tx_link_serial;
            thaw.report = ep[0].conn->links->loss_history_next;
            thaw.start = get_time_us();
            DEBUG_DEBUG(DEBUG_CATEGORY_ETCP, "Network resume till=%u through=%u serial=%llu time_us=%llu",
                thaw.from, thaw.through, (unsigned long long)thaw.serial, (unsigned long long)thaw.start);
        }
        if (i) stage_apply(s, queue_limit);
        if (!i || s->phase != stages[i-1].phase)
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network phase=%s time_us=%llu rate_kbps=%u reverse_kbps=%u",
                phases[s->phase], (unsigned long long)(get_time_us()-started), s->rate, s->reverse);
        unsigned dir = s->outage == NET_HOLD_ACK ? DUMMYNET_BACKWARD : DUMMYNET_FORWARD;
        const struct dummynet_stats* stats = dummynet_get_stats(channels[0], dir);
        uint64_t before = stats->recv, sent = stats->sent;
        unsigned queued = stats->queue_size;
        deadline += s->ms * 1000ULL;
        if (get_time_us() >= deadline) {
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Network missed stage %u phase=%s end_us=%llu now_us=%llu", i, phases[s->phase],
                (unsigned long long)(deadline-started), (unsigned long long)(get_time_us()-started));
            exit(1);
        }
        run_until(deadline, 1, phases[s->phase]);
        if (s->outage == NET_HOLD || s->outage == NET_HOLD_DATA || s->outage == NET_HOLD_ACK) {
            DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network hold ms=%u received=%llu queued_before=%u queued_after=%u direction=%s sent=%llu",
                s->ms, (unsigned long long)(stats->recv-before), queued, stats->queue_size,
                dir == DUMMYNET_FORWARD ? "DATA" : "ACK", (unsigned long long)(stats->sent-sent));
            if (s->outage != NET_HOLD)
                expect(stats->sent == sent && stats->queue_size, "held direction retains traffic without sending", stats->sent-sent, 0);
        }
    }
    uint64_t stop = get_time_us(), gap = stop-ep[1].last_delivery;
    if (thaw.start) {
        unsigned originals = 0;
        for (uint32_t seq = thaw.from+1; seq <= thaw.through; seq++) {
            const struct trace* t = &traces[0][seq];
            originals += t->first_rx && t->first_rx_number == t->first_number;
        }
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network thaw pending=%u originals=%u advances=%u first_us=%llu gap_us=%llu cleared_us=%llu retries=%llu",
            thaw.through-thaw.from, originals, thaw.advances, (unsigned long long)(thaw.first ? thaw.first-thaw.start : 0),
            (unsigned long long)thaw.gap, (unsigned long long)(thaw.last ? thaw.last-thaw.start : 0), (unsigned long long)thaw.after_first);
        expect(thaw.seen >= thaw.through, "cumulative ACK covers pre-resume DATA", thaw.seen, thaw.through);
        thaw.start = thaw.serial = 0;
    }
    if (gap > ep[1].max_gap) ep[1].max_gap = gap;
    if (source) source_sample(stop);
    struct dummynet_freeze_stats pauses;
    CHECK(!dummynet_get_freeze_stats(channels[0], &pauses));
    unsigned a = path_fresh[0]-first[0], b = path_fresh[1]-first[1];
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Network end_us=%llu gap_us=%llu p95_ms=%llu p99_ms=%llu pending=%llu first=%u second=%u "
        "originals=%u reordered=%u route0=%u route1=%u paused_us=%llu pauses=%llu burst_drops=%u",
        (unsigned long long)(stop-started), (unsigned long long)ep[1].max_gap, (unsigned long long)percentile(&ep[1],95),
        (unsigned long long)percentile(&ep[1],99), (unsigned long long)(source ? source_load.ready-ep[0].sent : 0), a, b,
        rx_originals, rx_reordered, route_packets[0], route_packets[1], (unsigned long long)pauses.paused_us,
        (unsigned long long)(pauses.events[0]+pauses.events[1]), series_dropped);
    if (burst > 1) expect(series_dropped == 3*burst, "three complete reverse ACK bursts", series_dropped, 3*burst);
    expect(ep[1].bytes > initial, "application progress during measurement", ep[1].bytes-initial, 1);
    if (split == 1) expect(a && b && (a > b ? a-b : b-a) <= 2, "equal distribution of fresh DATA", a, b);
    if (split == 2) expect(route_packets[0] && route_packets[1], "both network routes used", route_packets[0], route_packets[1]);
    if (source) etcp_tx_set_stream_queue(ep[0].conn, 0);
    measuring = 0; series_burst = 0;
    if (wifi) CHECK(!dummynet_set_microfreezes(channels[0], NULL, 0, 0));
    run_for(15000, 0, "drain");
    for (int i = 0; i < 2; i++) expect_at(i, 0, ep[i].sent == ep[1-i].received, "all messages delivered", ep[1-i].received, ep[i].sent);
    if (!strcmp(name, "11.1")) {
        struct ETCP_LINK* link = ep[0].conn->links;
        CHECK(link && link->diagnostic_id == generation && link->timeline.epoch == epoch);
        for (int i = 0; i < 2; i++)
            expect_at(i, 0, !ep[i].conn->unacked_bytes, "no unacknowledged DATA after recovery", ep[i].conn->unacked_bytes, 0);
    }
    if (recovery_log.file) {
        if (recovery_log.fault == NET_SINGLE) CHECK(ep[0].sent == 1);
        CHECK(!recovery_log.drop_seq && !ep[0].conn->unacked_bytes);
        recovery_event("finish", ep[0].conn->rx_ack_till, 0, ep[0].conn->ack_packets_count);
        ep[0].conn->diagnostic_on_rto = NULL;
        CHECK(!fclose(recovery_log.file));
        recovery_log.file = NULL;
        recovery_log.detail = 0;
    }
    split_links[0] = split_links[1] = NULL;
    etcp_rs_test_report = NULL;
    teardown();
    CHECK(!fclose(delivery_file)); delivery_file = NULL;
    u_free(traces[0]); traces[0] = default_traces[0]; trace_limit = TRACE_COUNT;
}

static void internet_trial(const char* name, unsigned seed, unsigned r, unsigned loss) {
    const char* schedule = getenv("UTUN_MULTIPATH_SCHEDULE");
    if (schedule) { CHECK(!r && !loss); network_trial(name, seed, schedule); return; }
    const struct internet_path* p = NULL;
    for (unsigned i = 0; i < sizeof(internet_paths)/sizeof(*p); i++)
        if (!strcmp(internet_paths[i].name, name)) p = &internet_paths[i];
    if (!p) DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Unknown internet path '%s'", name);
    CHECK(p && seed);
    int recovery = p->change == RECOVERY || p->change == RS_RETURN;
    int step = p->change == LOAD_STEP || p->change == RATE_STEP || p->change == RTT_STEP ||
        p->change == REVERSE_STEP || p->change == JITTER_STEP || p->change == RAMP_STEP;
    adaptive_rs = recovery || p->change == RS_AUTO || p->change == RS_BURST || (step && !strncmp(name, "rs-", 3));
    CHECK(!adaptive_rs || !r);
    CHECK(p->change != RS_RETURN || loss);
    case_name = name; trial_seed = seed; internet_reverse = p->reverse;
    const char* offered = getenv("UTUN_MULTIPATH_LOAD_PERCENT");
    if (step) {
        CHECK(!offered && !r);
        internet_source_kbps = p->change == LOAD_STEP ? 1200 : 1500;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet source kbps=%u high_kbps=1500 step_ms=%u", internet_source_kbps, sample_ms * 2 / 5);
    } else if (offered) {
        unsigned percent = read_number(offered, 100);
        internet_source_kbps = p->forward * percent / 100;
        CHECK(internet_source_kbps);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet source kbps=%u load_percent=%u", internet_source_kbps, percent);
    }
    const char *budget = getenv("UTUN_MULTIPATH_RS_BUDGET");
    source_load.enabled = adaptive_rs && internet_source_kbps && budget && read_number(budget, 1);
    const char *feedback = getenv("UTUN_MULTIPATH_QUEUE_FEEDBACK");
    if (source_load.enabled) source_load.feedback = feedback ? read_number(feedback, 3) : 3;
    noise.mode = getenv("UTUN_MULTIPATH_NOISE_MODEL");
    if (noise.mode) {
        slowdown.reduce = !strcmp(noise.mode, "probe");
        slowdown.enabled = slowdown.reduce || !strcmp(noise.mode, "observe");
        noise.tx = slowdown.enabled || !strcmp(noise.mode, "tx");
        noise.rx = !strcmp(noise.mode, "rx");
        CHECK(step && diagnostic_file && (noise.tx || noise.rx || !strcmp(noise.mode, "base")));
        const char* initial = getenv("UTUN_MULTIPATH_NOISE_US");
        if (initial) noise.initial_us = read_number(initial, 100000);
    }
    bidirectional = p->change == DUPLEX; low_load = input_delay_tb = 0;
    struct profile path = {p->rtt, p->forward, p->jitter, 0};
    setup(&path, 1, 1);
    srand(seed);
    internet_configure(p->rtt, p->forward, 0);
    if (r || adaptive_rs) {
        struct etcp_rs_limits limits = recovery && strcmp(name, "rs-return64") ? (struct etcp_rs_limits){128, 3} : etcp_rs_stream_default();
        etcp_rs_set_stream_limits(ep[0].conn, limits);
    }
    run_for(WARMUP_MS, 1, "warmup");
    if (r) CHECK(!etcp_rs_test_fixed(ep[0].conn->links, r));
    if (p->change == REVERSE_LOSS) reverse_loss = loss;
    unsigned forward_loss = p->change == REVERSE_LOSS ? 0 : loss;
    internet_configure(p->rtt, p->forward, recovery ? 20 : forward_loss);
    run_for(recovery ? 20000 : 2000, 1, "before");
    if (p->change == RS_RETURN) {
        expect(parity_out[0] > 0, "adaptive RS active on initial losses", parity_out[0], 1);
        internet_configure(p->rtt, p->forward, 0);
        run_for(9000, 1, "clean");
        uint64_t sent = parity_out[0];
        run_for(1000, 1, "clean");
        expect(parity_out[0] == sent, "no parity in last clean second", parity_out[0] - sent, 0);
    }
    if (recovery) internet_configure(p->rtt, p->forward, loss);
    if (p->change == RISE) internet_configure(p->rtt, 8000, loss);
    if (p->change == DETOUR) internet_configure(p->rtt + 50, p->forward, loss);
    if (p->change == FALL) internet_configure(p->rtt, 2000, loss);
    struct etcp_rs_diag start = etcp_rs_get_diag(ep[0].conn->links);
    rs_first_parity_us = rs_repair_sum_us = rs_first_count = 0;
    rs_comparison = (struct rs_comparison){0};
    begin_measure();
    uint64_t before = ep[1].bytes, parity = parity_out[0];
    int outage = p->change == BURST || p->change == RS_BURST;
    if (step) {
        unsigned high_ms = sample_ms * 2 / 5;
        source_load.fall_us = measure_start + high_ms * 1000ULL;
        if (p->change == LOAD_STEP) source_load.rise_us = measure_start;
        else {
            if (p->change == REVERSE_STEP) internet_reverse = 800;
            if (p->change == JITTER_STEP) profiles[0].random_ms = 30;
            if (p->change == RAMP_STEP) {
                DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet forward propagation increases by 120 ms over 1200 ms at unchanged capacity");
                dummynet_set_delay_sampler(channels[0], internet_ramp_delay);
            }
            internet_configure(p->rtt + (p->change == RTT_STEP ? 100 : 0), p->change == RATE_STEP ? 2000 : p->forward, loss);
        }
        run_for(high_ms, 1, "changed");
        if (p->change == RAMP_STEP) dummynet_set_delay_sampler(channels[0], NULL);
        if (p->change != LOAD_STEP) {
            internet_reverse = p->reverse;
            profiles[0].random_ms = p->jitter;
            internet_configure(p->rtt, p->forward, loss);
        }
        run_for(sample_ms - high_ms, 1, "restored");
    } else if (outage || p->change == HANDOVER) {
        unsigned pause = outage ? 60 : 200;
        uint64_t blocked = dummynet_get_stats(channels[0], 0)->blocked;
        for (unsigned left = sample_ms; left; ) {
            unsigned part = left > 2000 ? 2000 : left;
            if (part > pause) {
                unsigned directions = outage ? 1 : 2;
                for (unsigned dir = 0; dir < directions; dir++)
                    CHECK(!dummynet_set_mode(channels[0], dir, outage ? DUMMYNET_DROP : DUMMYNET_HOLD));
                run_for(pause, 1, "pause");
                for (unsigned dir = 0; dir < directions; dir++) CHECK(!dummynet_set_mode(channels[0], dir, DUMMYNET_RUN));
                part -= pause; left -= pause;
            }
            run_for(part, 1, "resume"); left -= part;
        }
        uint64_t discarded = dummynet_get_stats(channels[0], 0)->blocked - blocked;
        expect(outage ? discarded > 0 : !discarded, "forward DROP discards packets and HOLD retains them", discarded, outage);
    } else if (p->change == DETOUR || p->change == FALL) {
        run_for(sample_ms / 2, 1, "changed");
        internet_configure(p->rtt, p->forward, loss);
        run_for(sample_ms - sample_ms / 2, 1, "restored");
    } else run_for(sample_ms, 1, "steady");
    uint64_t kbps = (ep[1].bytes-before) * 8000 / (get_time_us()-measure_start);
    if (slowdown.start_tb && !slowdown.done) {
        DEBUG_WARN(DEBUG_CATEGORY_DEBUG, "Internet slowdown interrupted at measurement end");
        if (slowdown.timer) {
            CHECK(!uasync_cancel_timeout(ua, slowdown.timer));
            slowdown_release(NULL);
        }
    }
    if (noise.mode) DEBUG_INFO(DEBUG_CATEGORY_DEBUG,
        "Internet noise model=%s initial_us=%u injected=%u noisy=%u refreshed=%u confirmed=%u rejected=%u",
        noise.mode, noise.initial_us, noise.injected, noise.noisy, noise.refreshed, noise.confirmed, noise.rejected);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet result case=%s seed=%u R=%u loss_pm=%u app_kbps=%llu p95_ms=%llu max_gap_us=%llu parity=%llu",
        name, seed, r, loss, (unsigned long long)kbps, (unsigned long long)percentile(&ep[1],95),
        (unsigned long long)ep[1].max_gap, (unsigned long long)(parity_out[0]-parity));
    struct etcp_rs_diag finish = etcp_rs_get_diag(ep[0].conn->links);
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet RS first_us=%llu protected=%llu partial=%llu complete=%llu reports=%llu "
        "unrepairable=%llu unknown=%llu first_repairs=%llu repair_sum_us=%llu "
        "matched=%llu estimate_us=%llu send_us=%llu observed_us=%llu direct=%llu transit_us=%llu "
        "timely=%llu decode_us=%llu ack_count=%llu ack_us=%llu retry_count=%llu retry_lead_us=%llu "
        "originals=%llu original_lead_us=%llu original_estimate_us=%llu original_send_us=%llu",
        (unsigned long long)rs_first_parity_us, (unsigned long long)(finish.tx_data - start.tx_data),
        (unsigned long long)(finish.tx_partial - start.tx_partial), (unsigned long long)(finish.tx_complete - start.tx_complete),
        (unsigned long long)(finish.reports - start.reports), (unsigned long long)(finish.unrepairable - start.unrepairable),
        (unsigned long long)(finish.unknown - start.unknown), (unsigned long long)rs_first_count, (unsigned long long)rs_repair_sum_us,
        (unsigned long long)rs_comparison.matched, (unsigned long long)rs_comparison.estimate_us,
        (unsigned long long)rs_comparison.send_us, (unsigned long long)rs_comparison.observed_us,
        (unsigned long long)rs_comparison.direct, (unsigned long long)rs_comparison.transit_us,
        (unsigned long long)rs_comparison.timely, (unsigned long long)rs_comparison.decode_us,
        (unsigned long long)rs_comparison.ack_count, (unsigned long long)rs_comparison.ack_us,
        (unsigned long long)rs_comparison.retry_count, (unsigned long long)rs_comparison.retry_lead_us,
        (unsigned long long)rs_comparison.originals, (unsigned long long)rs_comparison.original_lead_us,
        (unsigned long long)rs_comparison.original_estimate_us, (unsigned long long)rs_comparison.original_send_us);
    expect(kbps > 0, "application progress during measurement", kbps, 1);
    if (p->change == RS_RETURN) expect(parity_out[0] > parity, "parity resumes after new losses", parity_out[0] - parity, 1);
    else if (recovery) expect(parity > 0, "adaptive RS active before recovery", parity, 1);
    else if (!adaptive_rs) expect(r ? parity_out[0] > parity : !parity_out[0], "actual parity consistent with requested mode", parity_out[0]-parity, !!r);
    uint64_t stopped = get_time_us(), accepted = ep[0].sent, delivered = ep[1].received;
    if (internet_source_kbps) source_sample(stopped);
    if (source_load.feedback & 1) etcp_tx_set_stream_queue(ep[0].conn, 0);
    measuring = 0; run_for(15000, 0, "drain");
    if (internet_source_kbps) {
        uint64_t cleared = source_load.drained_us ? source_load.drained_us : stopped;
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet load budget=%u changes=%u rollbacks=%u p99_ms=%llu pending=%llu drain_messages=%llu "
            "drain_ms=%llu source_peak_ms=%llu clear_ms=%llu uncleared=%d feedback=%u forward_cuts=%u first_cut_ms=%llu",
            source_load.enabled, source_load.changes, source_load.rollbacks, (unsigned long long)percentile(&ep[1], 99),
            (unsigned long long)(source_load.ready - accepted), (unsigned long long)(accepted - delivered),
            (unsigned long long)((get_time_us() - stopped) / 1000), (unsigned long long)source_load.peak_ms,
            (unsigned long long)(step ? (cleared - source_load.fall_us) / 1000 : 0), step && !source_load.drained_us,
            source_load.feedback, source_load.forward_cuts, (unsigned long long)source_load.first_cut_ms);
    }
    for (int i = 0; i < 2; i++) expect_at(i, 0, ep[i].sent == ep[1-i].received, "all messages delivered", ep[1-i].received, ep[i].sent);
    teardown();
}

int main(int argc, char** argv) {
    debug_config_init(); debug_set_level(DEBUG_LEVEL_ERROR); test_clock_init(10);
#ifdef ETCP_FOUR_STATE_TEST
    const char* noise_model = getenv("UTUN_MULTIPATH_NOISE_MODEL");
    if (argc != 6 || strcmp(argv[1], "internet") || (noise_model && strcmp(noise_model, "base"))) {
        DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Usage: bench_etcp_four_state internet NAME SEED R LOSS_PM (without noise experiments)");
        return 1;
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet controller=four-state STARTUP CRUISE PROBE DRAIN");
#elif defined(ETCP_ADAPTIVE_TEST)
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet controller=adaptive libutun STEADY GROW DRAIN");
#else
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Internet controller=legacy bbr_main");
#endif
    log_bbr_samples = getenv("UTUN_BBR_SAMPLES") != NULL;
    rtt_baseline = getenv("UTUN_MULTIPATH_RTT_BASELINE") != NULL;
    if (getenv("UTUN_TEST_DEBUG")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_DEBUG);
    if (getenv("UTUN_TEST_TRACE")) debug_set_category_level(DEBUG_CATEGORY_ETCP, DEBUG_LEVEL_TRACE);
    const char* target = getenv("UTUN_MULTIPATH_RS_TARGET_MS");
    if (target) {
        unsigned ms = read_number(target, 80);
        CHECK(ms && ms % 10 == 0);
        etcp_rs_test_target_us = ms * 1000;
    }
    const char* cover = getenv("UTUN_MULTIPATH_RS_COVER_PERCENT");
    if (cover) {
        etcp_rs_test_cover_percent = read_number(cover, 100);
        CHECK(etcp_rs_test_cover_percent);
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Multipath automatic RS target_us=%u cover_percent=%u",
        etcp_rs_test_target_us, etcp_rs_test_cover_percent);
    // Отдельные бенчмарки потерь/латентности сохраняют штатный threaded crypto.
    int fast_ack = argc > 1 && !strcmp(argv[1], "fast-loss-ack");
    if (argc > 1 && (fast_ack || !strcmp(argv[1], "fast-loss") || !strcmp(argv[1], "latency-10mbps"))) crypto_threads = 4;
    const char* worker_config = getenv("UTUN_MULTIPATH_CRYPTO_THREADS");
    if (worker_config) {
        char* end = NULL; errno = 0;
        unsigned long value = strtoul(worker_config, &end, 10);
        if (errno || end == worker_config || *end || value > 64) {
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Invalid UTUN_MULTIPATH_CRYPTO_THREADS='%s': expected 0..64", worker_config); return 1;
        }
        crypto_threads = (unsigned)value;
    }
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Multipath fixture: crypto_threads_per_direction=%u io=%s",
        crypto_threads, crypto_threads ? "worker-aware" : "local");
    if (!crypto_threads && argc == 6 && !strcmp(argv[1], "internet") && !strcmp(argv[2], "11.1"))
        test_clock_use_cpu_time();
    const char* duration = getenv("UTUN_MULTIPATH_SAMPLE_MS");
    if (duration) {
        char* end = NULL; errno = 0;
        unsigned long ms = strtoul(duration, &end, 10);
        if (errno || end == duration || *end || ms < 1000 || ms > 60000) {
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Invalid UTUN_MULTIPATH_SAMPLE_MS='%s': expected 1000..60000", duration); return 1;
        }
        sample_ms = ms;
    }
    video_bimodal = (argc == 2 || argc == 3) && !strcmp(argv[1], "video-bimodal");
    unsigned single_seed = 0;
    if (video_bimodal && argc == 3) {
        char* end = NULL; errno = 0;
        unsigned long value = strtoul(argv[2], &end, 10);
        if (errno || *end || !value || value > UINT_MAX || *argv[2] < '0' || *argv[2] > '9') {
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "video-bimodal expects a positive unsigned seed, got '%s'", argv[2]);
            return 1;
        }
        single_seed = (unsigned)value;
    }
    CHECK(socket_platform_init() == 0);
    const char* flow = getenv("UTUN_MULTIPATH_FLOW");
    if (flow) {
        flow_file = fopen(flow, "w"); CHECK(flow_file);
        CHECK(fputs("trial,side,path,event,time_us,first_serial,last_serial,bytes,planned_us,sent_us,marks,high,"
            "peer_ack_us,peer_rx_us,probe_us,drain_us,seed_Bps,attempt\n", flow_file) != EOF);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Multipath flow trace file=%s", flow);
    }
    const char* attempts = getenv("UTUN_MULTIPATH_ATTEMPTS");
    if (attempts) {
        attempts_file = fopen(attempts, "w"); CHECK(attempts_file);
        CHECK(fputs("trial,case,side,path,event,tx_us,attempt,bytes,peer_rx_us,peer_ack_us,ack_us,rtt_us,marks,min_us,safe_Bps,phase,wait_us,retry,line_bytes\n",
            attempts_file) != EOF);
    }
    const char* output = getenv("UTUN_MULTIPATH_CSV");
    if (output) { csv = fopen(output, "w"); CHECK(csv); fprintf(csv,
        "case,mask,phase,time_ms,direction,path,rtt_tb,pacing_kbps,inflight,cwnd,max_link_rtt_tb,jitter,send_q,local_recv_q,wire_bytes,"
        "unique_bytes,retries,channel_q,app_bytes,max_gap_us,dest_recv_q,needed_seq,queue_drops\n"); }
    char default_detail[] = "etcp-multipath-XXXXXX.csv";
    const char* detail = getenv("UTUN_MULTIPATH_DIAG");
    {
        const char* period = getenv("UTUN_MULTIPATH_DIAG_MS");
        if (period) {
            char* end = NULL; errno = 0;
            unsigned long ms = strtoul(period, &end, 10);
            if (errno || end == period || *end || ms < 10 || ms > 1000) {
                DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Invalid UTUN_MULTIPATH_DIAG_MS='%s': expected 10..1000", period); return 1;
            }
            diagnostic_period_us = ms * 1000;
        }
        if (detail) diagnostic_file = fopen(detail, "w");
        else {
            detail = default_detail;
            int fd = mkstemps(default_detail, 4);
            if (fd >= 0) { diagnostic_file = fdopen(fd, "w"); if (!diagnostic_file) close(fd); }
        }
        if (!diagnostic_file) {
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Cannot open multipath diagnostic file '%s': errno=%d", detail, errno); return 1;
        }
        char checks_path[strlen(detail) + sizeof(".checks.csv")];
        snprintf(checks_path, sizeof(checks_path), "%s.checks.csv", detail);
        checks_file = fopen(checks_path, "w");
        if (!checks_file) {
            DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Cannot open multipath checks file '%s': errno=%d", checks_path, errno); return 1;
        }
        char events_path[strlen(detail) + sizeof(".events.csv")];
        snprintf(events_path, sizeof(events_path), "%s.events.csv", detail);
        events_file = fopen(events_path, "w");
        if (!events_file) { DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Cannot open decisions '%s': errno=%d", events_path, errno); return 1; }
#ifdef ETCP_ADAPTIVE_TEST
        char rounds_path[strlen(detail) + sizeof(".rounds.csv")];
        snprintf(rounds_path, sizeof(rounds_path), "%s.rounds.csv", detail);
        rounds_file = fopen(rounds_path, "w");
        if (!rounds_file) { DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Cannot open probe rounds '%s' errno=%d", rounds_path, errno); return 1; }
        CHECK(fputs("time_us,side,path,phase,action,started_tb,deadline_tb,first_serial,last_serial,age_us,tx_bytes,rx_bytes,paired_bytes,"
            "tx_us,rx_us,window_us,intervals,busy,base_Bps,requested_Bps,prior_tx_Bps,prior_rx_Bps,tx_Bps,rx_Bps,error_Bps,queue_us,"
            "trend,forward_us,backward_us,reverse,rising,overload,clean,brake_pm,noise_us,hypothesis_Bps,expected_us,observed_us,fit,"
            "forecast,limit_before,limit_after,safe_Bps,pace_Bps,next_step_pm,new_deadline_tb,next_tb,"
            "weight_pm,samples,changes,large,fit_n,fit_sigma_us,fit_margin_us,fit_rise_us,"
            "tail_first,tail_through,tail_n,tail_paired_bytes,tail_tx_Bps,tail_rx_Bps,tail_tx_us,tail_rx_us,"
            "tail_rise_us,tail_margin_us,tail_ceiling_Bps,tail_confirmed,base_rtt_before_us,base_rtt_us,window_rtt_us,"
            "safe_before_B,tested_B,safe_B,applied_B,flight_B\n", rounds_file) != EOF);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Adaptive probe rounds file=%s", rounds_path);
#endif
        CHECK(fputs("trial,case,mask,time_us,side,path,kind,reason,from,to,cwnd_before,cwnd_after,safe_Bps,safe_cwnd,step_Bps,drain_Bps,"
            "forward_Bps,data_to_ack_us,marks,delay_us,jitter_us,min_rtt_us,rtt_us,seed_Bps,value,threshold,rx_pair,rx_tx_gap_us,"
            "rx_rx_gap_us,entry_pair,entry_tx_gap_us,entry_rx_gap_us,acked_bytes,delivery_interval_us,data_pending,loss_sources,forward_rate_reason,fresh_feedback,forward_rate_source\n", events_file) != EOF);
        CHECK(fputs("trial,case,mask,time_us,side,path,passed,actual,limit,check\n", checks_file) != EOF);
        CHECK(fprintf(diagnostic_file,
            "case,mask,phase,time_us,dt_us,side,path,app_count,app_bytes,fragment_count,fragment_bytes,send_count,send_bytes,"
            "wait_ack_count,wait_ack_bytes,recv_count,recv_bytes,send_fresh,send_retries,normalizer_bytes,pending_bytes,"
            "normalizer_waiter,normalizer_flush,unacked_bytes,admission_budget,flight_bytes,attempts,cwnd_bytes,pacing_Bps,"
            "bbr_mode,bbr_cycle,min_rtt_us,srtt_us,jitter_us,rto_us,bw_q16,ack_count,ack_timer,"
            "till_pending,urgent_reply,ack_oldest_us,attempt_oldest_us,pacer_debt_us,pacer_timer,pacer_ready_us,burst,stalled,"
            "rto_streak,channel_pending,channel_peak_since_reset,channel_delay_max_since_reset_us,wire_sent_bytes,"
            "channel_received_bytes,channel_lost,channel_dropped,app_delivered_bytes,data_tx_bytes,fresh_rx_bytes,"
            "data_packets,retries,ack_only_packets,ack_only_wire_bytes,ack_piggy_packets,ack_piggy_bytes,ack_entries,"
            "ack_delay_sum_us,ack_delay_max_us,early_ordinary_ack_entries,control_packets,bbr_samples,cwnd_limited_samples,"
            "app_limited_samples,rtt_min_us,rtt_max_us,ack_only_entries,ack_only_delay_sum_us,rtt_sum_us,rtt_samples,"
            "selection_checks,selection_window_blocked,selection_pacer_blocked,observed_states,flight_min,flight_max,"
            "cwnd_min,cwnd_max,send_peak_observed,ack_peak_observed,debt_min_us,debt_max_us,app_callback_suspended,"
            "app_resume_scheduled,fragment_callback_suspended,fragment_resume_scheduled,normalizer_waiter_deferred,"
            "tx_state,tx_scheduled,tx_delayed,tx_running,active_attempts,next_tx_seq,peer_ack_till,local_delivered_till,"
            "ordinary_ack_only_packets,early_ordinary_ack_packets,bbr_bw_hi0_q16,bbr_bw_hi1_q16,bbr_bw_lo_q16,"
            "bbr_inflight_hi,bbr_inflight_lo,bbr_ack_extra0,bbr_ack_extra1,bbr_ack_phase,cwnd_input,cwnd_target,"
            "cwnd_after_target,cwnd_model_cap,cwnd_output,rto_total,bbr_lost_bytes,"
            "target_cuts,model_cuts,ack_timing_attempt,ack_local_send_us,ack_peer_receive_us,ack_peer_created_us,"
            "ack_local_processed_us,ack_forward_clock_us,ack_backward_clock_us,ack_trend_interval_us,ack_clock_error_us,"
            "ack_forward_delta_us,ack_backward_delta_us,trial,trial_failures,bbr_phase,configured_rtt_ms,configured_kbps,"
            "configured_jitter_ms,loss_permille,dummynet,seed,gap_disabled,gap_repeats_disabled,acked_bytes,data_rx_bytes,"
            "udp_tx_bytes,udp_rx_bytes,loss_rto,loss_gap,loss_rs,"
            "fragment_head_bytes,send_head_bytes,rx_ref_us,rx_extra_us,rx_jitter_us,rx_marks,safe_Bps,safe_cwnd,app_delta_bytes,"
            "channel_sent_packets,channel_queue_sum_us,plain_bytes,ack_section_bytes,rs_parity_bytes,filler_bytes,"
            "retry_data_bytes,timed_first_sends,admission_sum_us,ready_sum_us,admission_max_us,ready_max_us,selector_window,"
            "selector_pacing,selector_io,selector_eligible,selector_chosen,other_section_bytes,rx_threshold_us,rx_clear_us,rx_drift_us,"
            "rx_high_windows,rx_low_windows,rx_dispatch_packets,rx_dispatch_sum_us,rs_k,rs_r,paced_recovery,filtered_Bps,filter_window_us,filter_span_us,filter_spread_us,filter_variation_pm,"
            "filter_spread_samples,filter_variation_samples,parity_rx_bytes,rate_wait,echo_us,echo_rtt_us,echo_tx_tb,"
            "rs_repairs,rs_first,rs_active,rx_ref_generation,ack_repeat_bytes,ack_repeat_piggy_bytes,ack_repeat_retired,ack_other_bytes,"
            "retry_line_bytes,parity_line_bytes,wait_window_us,wait_pacer_us,"
            "wait_io_us,wait_limit_us,measured_tx_Bps,measured_rx_Bps,error_Bps,rs_pauses,rs_resumes,"
            "line_starts,line_wait_us,line_peak_us,brake_pm,predictions,matches,data_min_line,data_max_line,short_data,recovering\n") > 0);
        debug_set_category_level(DEBUG_CATEGORY_DEBUG, DEBUG_LEVEL_INFO);
        DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Multipath diagnostics: period_us=%u file=%s checks=%s events=%s; snapshots buffered per trial",
            diagnostic_period_us, detail, checks_path, events_path);
    }
    const struct {
        const char* name;
        unsigned count, duplex;
        struct profile paths[PATHS];
        unsigned rx_delay_tb;
        int check_warmup_queue;
    } matrix[] = {
        {"equal",2,0,{{20,8000},{20,8000}}}, {"bandwidth",2,0,{{20,2000},{20,8000}}},
        {"rtt",2,0,{{20,8000},{200,8000}}}, {"fast-distant",2,0,{{20,2000},{200,8000}}},
        {"slow-distant",2,0,{{20,8000},{200,2000}}}, {"three",3,0,{{20,2000},{80,8000},{200,2000}}},
        {"bidirectional",2,1,{{20,2000},{80,8000}}}, {"duplex-slow",1,1,{{20,2000}},0,1},
        {"wifi",1,0,{{4,8000}}}, {"wifi-dispatch",1,0,{{0,8000,3}},30}
    };
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Multipath rate measurement: warmup_ms=%u sample_ms=%u; goodput threshold=85%% of full DATA ceiling",
        WARMUP_MS, sample_ms);
    size_t baseline = u_get_allocated_count();
    unsigned selected = 0;
    for (unsigned n = 0; n < sizeof(matrix)/sizeof(matrix[0]); n++) {
        if (argc > 1 && strcmp(argv[1], matrix[n].name)) continue;
        selected++;
        input_delay_tb = matrix[n].rx_delay_tb;
        bidirectional = matrix[n].duplex;
        case_name = matrix[n].name; unsigned count = matrix[n].count;
        uint64_t solo_sum = 0;
        for (unsigned p = 0; p < count; p++) solo_sum += measure_rate(matrix[n].paths, count, 1u << p, matrix[n].check_warmup_queue, 0);
        if (count > 1) measure_rate(matrix[n].paths, count, (1u << count)-1, matrix[n].check_warmup_queue, solo_sum * 90 / 100);
        CHECK(u_get_allocated_count() == baseline);
    }
    input_delay_tb = 0;
    struct { const char* name; unsigned count, broken, directions, sparse, ms; enum dummynet_mode mode; } faults[] = {
        {"drop",2,2,3,1,3000,DUMMYNET_DROP}, {"hold",2,2,3,1,3000,DUMMYNET_HOLD},
        {"drop-forward",2,2,1,1,3000,DUMMYNET_DROP}, {"drop-reverse",2,2,2,1,3000,DUMMYNET_DROP},
        {"short-hold",2,2,3,1,30,DUMMYNET_HOLD}, {"slow-drop",2,2,3,1,3000,DUMMYNET_DROP},
        {"two-stuck",3,6,3,1,3000,DUMMYNET_DROP}, {"load-drop",2,2,3,0,5000,DUMMYNET_DROP},
        {"load-hold",2,2,3,0,5000,DUMMYNET_HOLD}
    };
    for (unsigned n = 0; n < sizeof(faults)/sizeof(faults[0]); n++) {
        if (argc > 1 && strcmp(argv[1], faults[n].name)) continue;
        selected++;
        case_name = faults[n].name;
        bidirectional = 0;
        struct profile settings[] = {{20,8000},{20,8000},{20,2000}};
        if (!strcmp(case_name, "slow-drop")) settings[1].rtt_ms = 200;
        if (faults[n].count == 3) { settings[1].rtt_ms = 80; settings[2].rtt_ms = 200; }
        stalled(settings, faults[n].count, faults[n].broken, faults[n].directions, faults[n].mode, faults[n].sparse, faults[n].ms);
        CHECK(u_get_allocated_count() == baseline);
    }
    int path_args = 0;
#ifdef ETCP_ADAPTIVE_TEST
    const struct { const char* name; enum path_fault kind; unsigned amount; } cases[] = {
        {"path-freeze",FREEZE_PATH,350}, {"path-drop",DROP_PATH,500}, {"path-burst",DROP_SERIES,12},
        {"path-ack-burst",DROP_ACK_SERIES,4}, {"path-duplex",HALF_DUPLEX_LOSS,3000}, {"path-size",SIZE_LOSS,3000},
        {"path-all",DROP_BOTH,100}, {"path-hold-all",FREEZE_BOTH,350}, {"path-loop",PAUSE_LOOP,350}
    };
    for (unsigned n = 0; n < sizeof(cases)/sizeof(cases[0]); n++) {
        if (argc > 1 && strcmp(argv[1], cases[n].name)) continue;
        selected++;
        case_name = cases[n].name;
        path_args = argc == 5;
        unsigned amount = path_args ? (unsigned)atoi(argv[2]) : cases[n].amount;
        unsigned kbps = path_args ? (unsigned)atoi(argv[3]) : (cases[n].kind == DROP_SERIES ? 1000 : 8000);
        unsigned rtt = path_args ? (unsigned)atoi(argv[4]) : 20;
        CHECK(amount && amount <= 10000 && kbps && kbps <= 100000 && rtt && rtt <= 500);
        path_case(cases[n].kind, amount, kbps, rtt);
        CHECK(u_get_allocated_count() == baseline);
    }
#endif
    if (argc == 1 || !strcmp(argv[1], "periodic-distant")) {
        selected++; case_name = "periodic-distant"; bidirectional = 0;
        periodic_distant(); CHECK(u_get_allocated_count() == baseline);
    }
    if (argc == 1 || !strcmp(argv[1],"rtt-change")) {
        selected++; case_name = "rtt-change"; bidirectional = 0;
        changing_rtt(); CHECK(u_get_allocated_count() == baseline);
    }
    if (argc == 1 || !strcmp(argv[1], "cruise-probe")) {
        selected++; case_name = "cruise-probe"; bidirectional = 0;
        cruise_probe(); CHECK(u_get_allocated_count() == baseline);
    }
    if (argc == 1 || !strcmp(argv[1], "wifi-changing")) {
        selected++; case_name = "wifi-changing"; bidirectional = 0;
        changing_wifi(); CHECK(u_get_allocated_count() == baseline);
    }
    int internet = argc > 1 && !strcmp(argv[1], "internet");
    if (internet) {
        if (argc != 6) DEBUG_ERROR(DEBUG_CATEGORY_DEBUG, "Usage: %s internet NAME SEED R LOSS_PER_MILLE", argv[0]);
        CHECK(argc == 6);
        internet_trial(argv[2], read_number(argv[3], UINT_MAX), read_number(argv[4], 12), read_number(argv[5], 100));
        selected++; CHECK(u_get_allocated_count() == baseline);
    }
    int wifi_experiment = argc == 5 && (!strcmp(argv[1], "wifi-floor") || !strcmp(argv[1], "wifi-settle"));
    if (wifi_experiment) {
        unsigned rtt, seed;
        if (wifi_arguments(argv[2], argv[3], &rtt, &seed))
            selected += !strcmp(argv[1], "wifi-floor") ? wifi_floor_trial(rtt, seed, argv[4]) : wifi_settle_trial(rtt, seed, argv[4]);
        CHECK(u_get_allocated_count() == baseline);
    }
    if (argc == 2 && !strcmp(argv[1], "wifi-jitter-direction")) {
        selected++; case_name = argv[1]; bidirectional = 0;
        wifi_directional_jitter(); CHECK(u_get_allocated_count() == baseline);
    }
    const struct { const char* name; unsigned rtt_ms; } jitter_cases[] = {
        {"wifi-jitter-4", 4}, {"wifi-jitter-20", 20}, {"wifi-jitter-80", 80}, {"wifi-jitter-200", 200}
    };
    for (unsigned n = 0; argc == 2 && n < sizeof(jitter_cases) / sizeof(jitter_cases[0]); n++) {
        if (strcmp(argv[1], jitter_cases[n].name)) continue;
        selected++; case_name = jitter_cases[n].name; bidirectional = 0;
        wifi_jitter_matrix(jitter_cases[n].rtt_ms, baseline);
    }
    if (argc == 2 && (!strcmp(argv[1], "two-slot-recovery") || !strcmp(argv[1], "probe-repeat-rise"))) {
        selected++; case_name = argv[1]; bidirectional = 0;
        small_window_control(100, 8000, 2, !strcmp(argv[1], "probe-repeat-rise")); CHECK(u_get_allocated_count() == baseline);
    }
    if (argc > 1 && !strcmp(argv[1], "single-window")) {
        selected++; bidirectional = 0;
        case_name = "single-window-slow"; small_window_control(20, 256, 1, 0); CHECK(u_get_allocated_count() == baseline);
        case_name = "single-window-512"; small_window_control(4, 512, 1, 0); CHECK(u_get_allocated_count() == baseline);
        case_name = "single-window-fast"; small_window_control(20, 8000, 1, 0); CHECK(u_get_allocated_count() == baseline);
    }
    if (argc > 1 && (fast_ack || !strcmp(argv[1], "fast-loss"))) {
        selected++; case_name = "fast-loss"; bidirectional = 0;
        fast_loss_matrix(fast_ack); CHECK(u_get_allocated_count() == baseline);
    }
    if (argc > 1 && !strcmp(argv[1], "latency-10mbps")) {
        selected++; case_name = "latency-10mbps"; bidirectional = 0;
        latency_profile_trial(LATENCY_RTO); CHECK(u_get_allocated_count() == baseline);
        latency_profile_trial(LATENCY_GAP); CHECK(u_get_allocated_count() == baseline);
        latency_profile_trial(LATENCY_GAP_REPEAT); CHECK(u_get_allocated_count() == baseline);
    }
    if (argc == 1 || !strcmp(argv[1], "short-rtt-rise")) {
        const struct { const char* name; unsigned rtt_ms, jitter_ms; } cases[] = {
            {"rise-4-0", 4, 0}, {"rise-4-3", 4, 3}, {"rise-20-0", 20, 0}, {"rise-20-3", 20, 3}
        };
        selected++; bidirectional = 0;
        for (unsigned n = 0; n < sizeof(cases) / sizeof(*cases); n++) {
            case_name = cases[n].name;
            short_rtt_rise(cases[n].rtt_ms, cases[n].jitter_ms);
            CHECK(u_get_allocated_count() == baseline);
        }
    }
    if (video_bimodal || (argc == 2 && (!strcmp(argv[1], "video-rtt") || !strcmp(argv[1], "video-jitter")))) {
        selected++; case_name = argv[1]; bidirectional = low_load = 0;
        video_realtime = getenv("UTUN_TEST_REAL_TIME") != NULL && !getenv("UTUN_MULTIPATH_COARSE_POLL");
        test_clock_init(1); // Разрешение 100 мкс для измерения короткого пути.
        unsigned jitter = !strcmp(argv[1], "video-jitter");
        video_jitter_us = video_bimodal ? 6000 : jitter ? 1000 : 0;
        unsigned last = jitter ? 5000 : video_jitter_us;
        for (; video_jitter_us <= last; video_jitter_us += 2000) {
            video_trial(single_seed ? single_seed : 17); CHECK(u_get_allocated_count() == baseline);
            if (!single_seed) { video_trial(641); CHECK(u_get_allocated_count() == baseline); }
        }
    }
    CHECK(selected && (argc <= 2 || path_args || internet || wifi_experiment || video_bimodal));
    if (flow_file) CHECK(fclose(flow_file) == 0);
    if (attempts_file) CHECK(fclose(attempts_file) == 0);
    if (csv) CHECK(fclose(csv) == 0);
    if (diagnostic_file) {
        FILE* completed = diagnostic_file; diagnostic_file = NULL;
        CHECK(fclose(completed) == 0);
    }
    CHECK(fclose(checks_file) == 0);
    CHECK(fclose(events_file) == 0);
#ifdef ETCP_ADAPTIVE_TEST
    CHECK(fclose(rounds_file) == 0);
#endif
    DEBUG_INFO(DEBUG_CATEGORY_DEBUG, "Multipath completed: failures=%u", failures);
    test_clock_finish(); socket_platform_cleanup(); return failures ? 1 : 0;
}
