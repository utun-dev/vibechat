/* BBR рассчитывает окно и темп отправки DATA для одного ETCP_LINK по скорости доставки
 * и минимальному RTT. Их произведение (BDP) оценивает объём данных, заполняющий путь.
 * Для отправки целого фрагмента нужны место в окне и разрешение шейпера по времени.
 *
 * Разделение ответственности
 * • Измерители пути оценивают скорость, задержку, шум и потери. Они же определяют свежесть замера.
 * • BBR на каждом UDP-пути выбирает темп и окно DATA, проверяет запас полосы и разгружает очередь.
 * • ETCP отвечает за надёжную доставку принятых данных, ACK, повторы и выбор пути.
 *   Планировщик соблюдает окно DATA, шейпер учитывает новые DATA, повторы и проверочные пакеты.
 * • RS подбирает защиту каждого пути по потерям в пределах общего бюджета STREAM.
 * • STREAM выбирает профиль, бюджет защиты и распределяет видео между соединениями.
 *   Если даже без RS полезной полосы мало, подачу меняет STREAM. BBR не управляет кадрами.
 *
 * Рабочий темп, физическая скорость приёма и полезная доставка приложению — разные величины.
 * При малом спросе по доставке видна лишь нижняя граница возможностей пути.
 *
 * Порядок работы в uasync-потоке ETCP
 * 1. После bbr_init создать состояние пути в etcp_tx_link_init, вызвать etcp_tx_link_start_bbr.
 * 2. Родной UDP использует etcp_adaptive.h. После TX учитывать полную стоимость передачи.
 *    По каждому точному ACK обновить измерения, один раз после всей датаграммы выбрать окно и темп.
 * 3. На остальных транспортах использовать bbr_start_bootstrap и bbr_main для каждой попытки.
 *    Прежняя UDP-модель с bbr_passive_tx/ack и bbr_udp_tx_limits доступна для контрольных экспериментов.
 * 4. При потере вызвать bbr_note_loss. Накопленные байты и источники потерь передать
 *    со следующим точным ACK. Таймер пробы UDP может вернуть прежние лимиты и без ACK.
 *
 * Что видно из одного подтверждения (bbr_rate_sample)
 * • rtt_us — время пути туда и обратно. data_to_ack_us включает ещё и ожидание отправки ACK у пира.
 * • forward_rate — как быстро пир принимал данные. Пачка ACK может вернуться гораздо быстрее, чем приходили DATA.
 * • forward.delay_us — насколько выросла задержка по дороге к пиру. Обратная дорога ACK сюда не входит.
 * • tx_in_flight — сколько байтов ждали ответа при отправке. is_app_limited предупреждает, что данных могло не хватать.
 * • lost — байты попыток, которые транспорт счёл потерянными с прошлого точного ACK, в том числе по тайм-ауту.
 *   Какие именно попытки пир пропустил или получил слишком поздно, видно в ETCP_LINK.loss_history (etcp_connections.h).
 *
 * Окно и MSS указаны в байтах DATA. Темп и RX на UDP — Б/с линии Ethernet с FCS, преамбулой и IFG,
 * внутренние bw_* — байты/мкс Q16, коэффициенты — Q8. Один такт TB равен 100 мкс.
 * relTT (Relative Transit Time) = peer_RX − local_TX. Разность включает смещение
 * часов узлов, поэтому для оценки изменения прямой задержки сравнивают два relTT.
 *
 * Схемы и примеры — html/docs/bbr.html. Формулы и пороги — etcp_bbr_doc.md.
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BBR_SCALE  8
#define BBR_UNIT   (1 << BBR_SCALE)
#define BW_SCALE   16  // bw_*: байты/мкс Q16; диапазон до 65 GB/s, pacing API насыщается на UINT32_MAX B/s
#define BW_UNIT    (1 << BW_SCALE)

#define BBR_STARTUP_PACING_GAIN  (BBR_UNIT * 277 / 100 + 1)
#define BBR_STARTUP_CWND_GAIN    (BBR_UNIT * 2)
#define BBR_DRAIN_GAIN           (BBR_UNIT * 1000 / 2885)
#define BBR_CWND_GAIN            (BBR_UNIT * 2)
#define BBR_STARTUP_QUEUE_BUDGET_US 20000 // Порог добавочного RTT для выхода из STARTUP.
#define BBR_PROBE_RTT_CWND_GAIN  (BBR_UNIT * 1 / 2)
#define BBR_CWND_MIN_TARGET      4
#define BBR_UDP_CWND_MIN_BYTES   (32U * 1024U)
#define BBR_UDP_MIN_BYTES_PER_SEC   (500000U / 8U) // на UDP в байтах линии в секунду
#define BBR_BOOTSTRAP_CWND_BYTES (64U * 1024U)
#define BBR_BOOTSTRAP_BYTES_PER_SEC   (10000000U / 8U) // на UDP в байтах линии в секунду
#define BBR_UDP_BOOTSTRAP_MSS    6U // короткая серия, включая мелкие служебные DATA
#define BBR_UDP_STARTUP_JITTER_US 5000u // Порог разброса DATA RTT для уточнения первой пары и запаса окна.
#define BBR_UDP_STARTUP_ROUNDS   3u // Первая граница на выходе из bootstrap и ещё два оборота ACK.
#define BBR_FULL_BW_THRESH       (BBR_UNIT * 5 / 4)
#define BBR_FULL_BW_CNT          3
#define BBR_LOSS_THRESH          (BBR_UNIT * 2 / 100)
#define BBR_BETA                 (BBR_UNIT * 30 / 100)
#define BBR_INFLIGHT_HEADROOM    (BBR_UNIT * 15 / 100)
#define BBR_EXTRA_ACKED_GAIN     BBR_UNIT
#define BBR_EXTRA_ACKED_WIN_RTTS 5
#define BBR_ACK_EPOCH_ACKED_RESET_THRESH (1U << 20)
#define BBR_EXTRA_ACKED_MAX_US   (100 * 1000)
#define BBR_FULL_LOSS_CNT        6
#define BBR_BW_PROBE_MAX_ROUNDS  63
#define BBR_BW_PROBE_RAND_ROUNDS 2
#define BBR_BW_PROBE_BASE_US     (2 * 1000000)
#define BBR_BW_PROBE_RAND_US     (1 * 1000000)
#define BBR_PROBE_RTT_WIN_MS     5000
#define BBR_MIN_RTT_WIN_SEC      10
#define BBR_PROBE_RTT_MS         200
#define ETCP_ACK_CLOCK_DRIFT_PPM 140 // Запас для двух часов по ±6с/сутки (относительно до 138.9 ppm).

enum bbr_mode         { BBR_STARTUP = 0, BBR_DRAIN = 1, BBR_PROBE_BW = 2, BBR_PROBE_RTT = 3 };
enum bbr_bw_probe_cyc { BBR_BW_PROBE_UP = 0, BBR_BW_PROBE_DOWN = 1, BBR_BW_PROBE_CRUISE = 2, BBR_BW_PROBE_REFILL = 3 };
enum bbr_ack_phase    { BBR_ACKS_INIT = 0, BBR_ACKS_REFILLING, BBR_ACKS_PROBE_STARTING, BBR_ACKS_PROBE_FEEDBACK, BBR_ACKS_PROBE_STOPPING };

/* Источник сигнала о потере попытки, а не доказательство потери пакета в сети. */
enum bbr_loss_source { BBR_LOSS_RTO = 1, BBR_LOSS_GAP = 2, BBR_LOSS_RS = 4 };

/* Состояние прямого пути по оценке получателя, передаётся одним байтом ACK. */
enum bbr_forward_mark { BBR_FWD_VALID = 1, BBR_FWD_QUEUE = 2, BBR_FWD_LOSS = 4, BBR_FWD_DRAINED = 8, BBR_FWD_NOISY = 16 };
#define BBR_FWD_MASK 31u
#define BBR_FORWARD_DELAY_WINDOWS 2u // Число окон для реакции фильтра задержки на прямом пути.

/* Скорость для диагностики, Б/с. Специальные значения границ проверяет вызывающий. */
static inline uint64_t bbr_bw_bytes_per_sec(uint32_t bw_q16) {
    return (uint64_t)bw_q16 * 1000000 / BW_UNIT;
}

/* Тот же перевод с насыщением для 32-битных полей монитора и событий. */
static inline uint32_t bbr_bw_bytes_per_sec32(uint32_t bw_q16) {
    uint64_t rate = bbr_bw_bytes_per_sec(bw_q16);
    return rate > UINT32_MAX ? UINT32_MAX : (uint32_t)rate;
}

/* Профили проб. DEFAULT выбирает штатный TAPERED, остальные задаются явно. */
enum bbr_udp_probe_shape {
    BBR_UDP_PROBE_DEFAULT, BBR_UDP_PROBE_STEP, BBR_UDP_PROBE_LINEAR_HALF, BBR_UDP_PROBE_LINEAR, BBR_UDP_PROBE_EASE_OUT,
    BBR_UDP_PROBE_GUARDED,
    BBR_UDP_PROBE_TAPERED
};
/* Оценка прямого пути по ACK. У задержки и пропусков разные окна наблюдения. */
struct bbr_forward_sample {
    uint32_t delay_us, jitter_us; // Добавка к базовому времени в прямую сторону и шум после фильтрации.
    uint8_t marks;                  // Маска BBR_FWD_*. Без VALID могут сохраняться QUEUE и LOSS.
    uint8_t missing, missing_p95;   // Пропуски в окне физических DATA и p95 фоновых окон, в пакетах.
    uint8_t multiple_data; // В завершённом окне задержки приёмник наблюдал хотя бы два DATA.
};

/* Результат проверки стартовой пары UDP по счётчику приёмника или записям одной пачки ACK. */
struct bbr_pair_diag {
    const char* reason;       // Статическая строка из ветки решения, NULL если источник не проверялся.
    uint64_t tx_us, rx_us;    // Расстояние между двумя отправками и приёмами, мкс.
};

/* Источник скорости по часам RX. Значение имеет смысл только при ненулевом forward_rate. */
enum bbr_rx_source { BBR_RX_FLIGHT, BBR_RX_QUEUED_SINGLE, BBR_RX_PACED, BBR_RX_PACED_PAIR };

/* Снимок пути при обработке ACK. Нулевое время означает отсутствие измерения. */
struct bbr_rx_point {
    uint64_t bytes, time_us; // Байты линии с отдельными ACK до последнего DATA или parity и время его приёма у пира.
    uint64_t tx_serial;      // Последняя локальная отправка DATA на этом пути к моменту обработки ACK.
};

/* Замер доставки нативного UDP по накопительным байтам и времени приёмника из ACK.
 * Один снимок за 20 мс сохраняет до двух секунд истории для выбора окна. */
#define BBR_RX_SAMPLE_US 20000u
#define BBR_RX_HISTORY_US 2000000u
#define BBR_RX_FILTER_POINTS (1u + BBR_RX_HISTORY_US / BBR_RX_SAMPLE_US)
struct bbr_delivery_point {
    uint64_t time_us, bytes; // Правый край замера по часам RX и накопленные байты линии из bbr_rx_point.
    int64_t rel_tt_us;       // relTT подтверждённой попытки DATA со смещением часов.
    uint32_t ordinal;        // Номер возрастающей отметки RX, включая отметки между снимками.
};
/* Сглаженная доставка UDP. Окно растёт при разбросе relTT или скорости. Простой и PROBE_RTT очищают историю. */
struct bbr_delivery_filter {
    struct bbr_delivery_point points[BBR_RX_FILTER_POINTS];
    unsigned next, count; // Следующий слот и число заполненных слотов.
    uint64_t seen_us, seen_bytes, stats_us; // Последняя принятая точка RX и время пересчёта разброса.
    uint64_t left_us, cruise_floor_us; // Последний опубликованный левый край и граница при выходе из разгона.
    uint32_t ordinal, rate, window_us, span_us; // Номер отметки, доставка Б/с, желаемая и фактическая длина окна.
    uint32_t spread_us, variation_pm; // p90−p10 relTT и p85 относительных изменений скорости в промилле.
    uint8_t spread_count; // Число временных отметок для p90−p10. Для ранней оценки нужно пять, для paced recovery восемь.
    uint8_t variation_count; // Число сравнений соседних интервалов. Менее трёх — разброс неизвестен.
    uint8_t startup; // Последний снимок был сделан в разгоне.
};

/* История пассивного измерения пути. Окно начинается каждые half_us, длится два шага.
 * Каждая попытка обновляет максимум два окна. ACK попадает в них по времени исходного TX. */
#define BBR_RTT_WINDOWS 16
struct bbr_rtt_window {
    uint64_t bytes;                // Стоимость отправленных DATA на линии до обработки ACK.
    uint32_t pending, rtt_us;      // Сколько ACK ждём и минимум сырых RTT (0 до первого ACK).
    int64_t rel_tt_us;             // Минимум relTT за окно со смещением часов.
    uint64_t after_serial;         // Первый DATA после передачи объёма предыдущего независимого окна.
    uint64_t sample_tx_us;         // Время отправки DATA с лучшим RTT после этой границы.
    int64_t sample_rel_tt_us;      // relTT именно этого DATA.
    uint32_t sample_rtt_us;        // RTT этого DATA, 0 при отсутствии измерения.
};

/* Короткая история по времени прихода ACK. Для отмены старого подтверждения важен
 * размах исходных TX, даже если за это время набралось меньше 16 КиБ. */
#define BBR_RTT_RECENT_SLOTS 12
struct bbr_rtt_recent {
    uint64_t slot;                 // Абсолютный номер интервала ACK по 10 мс.
    uint64_t first_us, last_us;    // Крайние TX при произвольном порядке прихода ACK.
    int64_t rel_tt_us;             // Минимум relTT с постоянным смещением часов.
    uint32_t rtt_us, count;        // Сырой минимум RTT и число валидных попыток.
};

/* В PROBE_RTT сохраняем лучший чистый участок, даже если позже пришёл сигнал потери. */
struct bbr_rtt_hold {
    uint64_t first_us, last_us;    // Границы TX текущего участка без признаков перегрузки.
    uint64_t tx_us, best_tx_us;    // TX минимума текущего и лучшего пригодного участка.
    uint32_t count, min_us;        // Число валидных замеров и минимум текущего участка.
    uint32_t best_us, breaks;      // Лучший минимум на участке от 80 мс, число разрывов.
    uint32_t max_us;               // Наибольший RTT чистых DATA за всё удержание, для проверки разброса.
    uint32_t step_min_us;          // Устойчивый повышенный минимум ступени для сверки, не входит в минимум удержания.
};

/* Первые ступени планового PROBE_RTT на UDP. Нулевой rate оставляет обычное осушение.
 * Сравниваем два последовательных интервала по TX, даже если ACK приходят пачками. */
struct bbr_rtt_step {
    uint64_t start_tb;             // Начало наблюдения после достижения лимита inflight.
    uint32_t rate, cwnd;           // Временные ограничения DATA в байтах/с и байтах.
    uint32_t base_us, jitter_us;   // Снимок пути перед пробой, общий для обеих ступеней.
    uint32_t ack_budget_us, half_us; // Запас на полный оборот ACK и длительность одного интервала.
    uint32_t limit_us;             // Допуск на разброс минимумов без повышения базового RTT.
    uint8_t pct, second;           // Процент safe_rate и признак более глубокой второй ступени.
    struct {
        uint32_t count, rtt_us;    // Число чистых DATA и минимум RTT интервала.
        int64_t rel_tt_us;         // Независимый минимум relTT с постоянным смещением часов.
    } part[2];
};

/* Проверка minRTT в CRUISE. Две независимые пары с ростом объёма могут заменить плановую пробу.
 * Повышение опоры требует активной проверки после осушения. */
struct bbr_passive_rtt {
    struct bbr_rtt_window windows[BBR_RTT_WINDOWS];
    struct bbr_rtt_recent recent[BBR_RTT_RECENT_SLOTS]; // Последние 120 мс с точностью до одного слота.
    uint32_t jitter_us;            // Типичный разброс минимумов двух непересекающихся окон, только для допуска.
    uint64_t origin_us, first_serial, last_tx_us; // Начало серии и контроль простоя/смены пути.
    uint64_t current, next;        // Номера последнего открытого и следующего проверяемого окна.
    uint32_t half_us, anchor_us;   // Шаг серии, опорный RTT без пассивного повышения.
    struct bbr_rtt_hold hold;      // Кандидат на повышение опоры после осушения.
    uint32_t hold_min_us;          // Минимум новых DATA, действительно отправленных при удержании PROBE_RTT.
    uint32_t elevated;             // Подряд закрытые окна со сдвигом RTT или relTT после подтверждения.
    uint64_t accepted, prior_us, sample_us; // Номер последнего подтверждения и TX двух независимых измерений.
    int64_t sample_rel_tt_us;      // Контроль скачка часов между подтверждениями.
    uint32_t sample_rtt_us;        // Фактическое измерение для обновления короткого минимума.
    uint64_t bytes[2];             // Снимок сравнения на случай вытеснения окон до решения BBR.
    int64_t rel_tt_us[2];          // Минимумы relTT до и после роста объёма.
    uint32_t rtt_us[2];            // Минимумы RTT тех же окон.
    uint32_t checked, growth, matched, skipped; // Счётчики статистики линка.
    const char* reason;            // Итог последней проверки для диагностики.
};

/* Последняя проверка minRTT остаётся видимой в мониторе после выхода из PROBE_RTT.
 * Причины — те же статические строки, что в логах. В управлении окном снимок не участвует. */
struct bbr_rtt_diag {
    uint64_t at_tb;                // Начало проверки по локальным часам, такты 100 мкс.
    const char* passive;           // Подтверждение или причина, по которой нужны активные измерения.
    const char* method;            // passive, step1, step2, full или rebase. NULL до первой проверки.
    const char* reason;            // Почему выбрана текущая ступень или полное осушение.
    const char* result;            // Итог проверки либо NULL, пока она идёт.
    uint32_t base_us, jitter_us;   // Опора и шум, использованные при выборе плана.
    uint8_t pct;                   // Процент безопасной скорости на последней применённой ступени.
};

/* Один точный ACK на одном пути. Поля обратной связи UDP требуют свежего отчёта.
 * Ноль в interval_us или rtt_us означает, что соответствующего измерения нет. */
struct bbr_rate_sample {
    uint32_t delivered;       // Все подтверждённые за интервал байты, включая текущую попытку.
    uint32_t interval_us;     // max(ΔTX, ceil(delivered × Δt_RX / Δbytes_RX)), без базы RX — max(ΔTX, ΔACK).
    uint32_t rtt_us;          // Оборот этой попытки за вычетом удержания ACK на приёмнике.
    uint32_t acked_bytes;     // Размер DATA в окне ETCP, без заголовков.
    uint32_t acked_line;      // Стоимость этой попытки для delivered. При отсутствии размера линии равна acked_bytes.
    uint32_t prior_delivered; // Снимок счётчика доставки при отправке, по модулю 2³².
    uint32_t tx_in_flight;    // Занятые байты пути при отправке, включая эту попытку.
    int lost;                 // Байты попыток, списанных по причинам loss_sources с предыдущего точного ACK, максимум INT_MAX.
    int is_app_limited;       // При отправке не было ожидающих DATA либо шёл PROBE_RTT.
    uint8_t loss_sources;     // Маска bbr_loss_source для lost, 0 без известного источника.
    struct bbr_forward_sample forward; // Прямой путь по отчёту приёмника UDP.
    uint8_t is_native_udp;    // Нативный UDP в любой фазе, включая STARTUP.
    uint8_t data_pending;     // В момент ACK есть ожидающие DATA. is_app_limited относится к моменту TX.
    uint8_t udp_probe_max_pct, udp_probe_budget_pct; // Стенд. Нули задают штатный шаг до 16% и бюджет 50% масштаба очереди.
    uint8_t udp_probe_shape;  // Профиль подъёма к цели пробы из bbr_udp_probe_shape.
    uint32_t data_to_ack_us;  // Полный оборот с удержанием ACK на пире. 0 без свежего отчёта UDP.
    uint32_t window_limit;    // Потолок окна одного пути из bbr_max_cwnd, байты.
    uint32_t forward_rate;    // Короткий замер доставки по часам RX, Б/с. При нуле см. forward_rate_reason.
    uint32_t rtt_jitter_us;    // EWMA отклонения DATA RTT для разгона UDP и выбора глубины PROBE_RTT.
    uint32_t pacer_slack_us;   // Максимальный кредит шейпера плюс допустимый долг при допуске DATA.
    uint8_t rx_source;         // bbr_rx_source: обычный flight или два последовательных оригинальных DATA.
    int64_t rel_tt_us;         // relTT = RX − TX точной попытки. Используется только с действительной rx_point.
    struct bbr_rx_point rx_point; // Последняя принятая точка физической доставки из свежего ACK.
    uint32_t bootstrap_rate;   // UDP: Б/с линии по короткой серии настоящих отправок, 0 — ещё нет пригодной серии
    struct bbr_pair_diag bootstrap_rx_pair, bootstrap_entry_pair; // Проверка пары по счётчику RX и по одной пачке ACK.
    const char* forward_rate_reason; // Почему на этом UDP ACK нельзя измерить скорость (NULL при наличии оценки).
    uint64_t forward_sent_tb; // TX подтверждённой попытки в тактах TB. 0 без свежего отчёта UDP.
};

/* Метка источника RX для лога и CSV среза этого ACK. */
static inline const char* bbr_rx_source_name(const struct bbr_rate_sample* rs) {
    if (!rs->forward_rate) return "none";
    if (rs->rx_source == BBR_RX_PACED_PAIR) return "paced-pair";
    return rs->rx_source == BBR_RX_PACED ? "paced" : rs->rx_source == BBR_RX_QUEUED_SINGLE ? "queued-single" : "flight";
}

/* Наблюдатель модельного окна до ограничений ETCP. Назначать после bbr_init. */
typedef void (*bbr_cwnd_update_fn)(void* ctx, uint32_t new_cwnd);

/* Последний расчёт окна: реальные значения между ограничителями, без повторного вычисления в диагностике.
 * target/model_cap=0 — соответствующий расчёт пропущен (fast path/нет новых ACK). Все размеры в DATA-байтах. */
struct bbr_cwnd_snapshot {
    uint32_t input, target, after_target; // Окно на входе, цель с резервом и результат приближения к ней.
    uint32_t model_cap, output;           // Ограничение модели и окно до применения лимитов ETCP.
};

/* Настройки UDP-линка после ограничения модели по окну ETCP и текущей фазе BBR. */
struct bbr_udp_tx_limits {
    uint32_t cwnd;   // Номинальное окно в DATA-байтах.
    uint32_t pacing; // Ставка шейпера в DATA-байтах/с. При восстановлении может быть ниже обычного минимума.
    uint32_t flight_limit_bytes; // Сколько DATA разрешено держать в пути с учётом BDP и текущей фазы.
};

/* Фазы для лога и общей временной шкалы, 0 означает отсутствие модели. */
enum bbr_diag_phase {
    BBR_DIAG_NONE, BBR_DIAG_STARTUP, BBR_DIAG_DRAIN, BBR_DIAG_RTT,
    BBR_DIAG_UP, BBR_DIAG_DOWN, BBR_DIAG_CRUISE, BBR_DIAG_REFILL, BBR_DIAG_CRUISE_PROBE, BBR_DIAG_PHASE_COUNT
};
enum bbr_diag_reason {
    BBR_DIAG_PHASE_CHANGE, BBR_DIAG_PROBE_LOSS, BBR_DIAG_FLAT_BW, BBR_DIAG_PREVIOUS_HI,
    BBR_DIAG_RTT_PROBE, BBR_DIAG_LOSS_BOUNDS, BBR_DIAG_STARTUP_LOSS, BBR_DIAG_STARTUP_DELAY,
    BBR_DIAG_RESET, BBR_DIAG_FORWARD_QUEUE, BBR_DIAG_FORWARD_LOSS, BBR_DIAG_FEEDBACK_TIMEOUT,
    BBR_DIAG_PROBE_ACCEPTED, BBR_DIAG_NO_DATA, BBR_DIAG_DRAINED, BBR_DIAG_PROBE_QUEUE_GUARD,
    BBR_DIAG_NO_TX_GAIN, BBR_DIAG_NOISY, BBR_DIAG_WINDOW_LIMIT, BBR_DIAG_WINDOW_PROBE, BBR_DIAG_WINDOW_ACCEPTED, BBR_DIAG_REASON_COUNT
};
#define BBR_DIAG_HISTORY 8

/* ACK за пробу UP или CRUISE_PROBE. at_hi_bytes использует окно и hi до обработки ACK. */
struct bbr_probe_diag {
    uint64_t started_tb; // Начало пробы. Ноль у события без завершённой пробы.
    uint64_t acked_bytes, limited_bytes, at_hi_bytes; // Подтверждено всего, при упоре в окно и из них при cwnd >= hi.
    uint64_t lost_bytes; // Потери за пробу по данным ACK.
    uint32_t hi_start, rounds; // Начальный inflight_hi и число начатых ACK-раундов.
    uint8_t loss_sources;
};

/* Один итог на смену фазы или реакцию на потерю. Значения hi/lo и окно — DATA-байты;
 * before/after относятся к одному решению модели, probe описывает завершённый UP или CRUISE_PROBE.
 * При reset и откате по таймеру измерения ACK отсутствуют. */
struct bbr_diag_event {
    uint64_t at_tb;
    struct bbr_probe_diag probe;
    uint32_t hi_before, hi_after, lo_before, lo_after, cwnd_before, cwnd_after;
    uint32_t flight, sample_flight;   // В пути после ACK и на момент отправки подтверждённого DATA.
    uint32_t loss_bytes, loss_threshold; // Потери на этом ACK и порог по sample_flight.
    uint32_t rtt_us, delivery_Bps;    // RTT и скорость, использованные на этом ACK.
    struct bbr_forward_sample forward;
    uint8_t from, to, reason; // Фазы и причина из bbr_diag_phase и bbr_diag_reason.
    uint8_t loss_sources, cwnd_limited; // Источники потерь и признак заполненного окна до ACK.
};

/* Тихая UDP-проба. Неподтверждённую прибавку разрешается держать только до deadline_tb. */
struct bbr_udp_probe {
    uint64_t started_tb, deadline_tb; // Начало и предельный срок шага. При deadline_tb=0 активного шага нет.
    uint64_t next_tb, drain_tb; // Ближайшая следующая проба и последний вход или выход из DOWN.
    uint64_t confirm_tb, feedback_after_tb; // Не раньше этого времени и только ACK за DATA, отправленную после границы наблюдения.
    uint64_t ramp_end_tb; // Плановая метка достижения цели. 0 — цель уже применена либо подъёма нет.
    uint32_t safe_rate, safe_cwnd;   // Рабочие Б/с шейпера и окно DATA для отката. На старте это начальные значения.
    uint32_t step_rate, step_cwnd;   // Цель активной пробы, действительна при deadline_tb != 0.
    uint32_t drain_rate, drain_cwnd; // Временные ограничения в DOWN.
    uint32_t peak_data_to_ack_us; // Затухающий пик полного оборота DATA → ACK для выбора срока пробы.
    uint32_t baseline_us;     // Опорный RTT пробы.
    uint32_t repeat_rx_Bps, repeat_interval_tb; // RX первой отменённой пробы серии (0 — нет серии), интервал от старта последней пробы.
    struct bbr_rx_point drain_rx; // Начало измерения оставшихся в сети DATA при входе в DOWN, до снижения pacing.
    uint8_t last_down_reason; // FORWARD_QUEUE или FORWARD_LOSS для распознавания повторной перегрузки, 0 без серии.
    uint8_t draining;         // В DOWN ждём уменьшения flight и свежего отчёта DRAINED.
    uint8_t rebase; // После долгого DOWN открыть новую опору прямого пути в осушенном PROBE_RTT.
    uint8_t step_rank, step_pct; // Индекс следующей прибавки и запрошенный процент активной пробы.
    uint8_t shape; // Профиль активной пробы. Не меняется при её обработке.
    uint8_t paced_recovery; // Непрерывная подача с измеренным pacing после выхода из окна в один DATA.
    uint8_t extended_horizon; // Фиксированные таймеры требуют больше 4 minRTT; решение заморожено при запуске пробы.
    uint8_t small_pacing_step; // Вынужденная проба до 1% у границы окна или бюджета сериализации.
};

/* Модель одного пути. Границы bw_lo и inflight_lo временно ограничивают рост после потерь.
 * UINT32_MAX у границы снимает ограничение, у минимума RTT означает отсутствие измерения. */
struct bbr {
    uint32_t min_rtt_us;           // принятый долгий минимум RTT, мкс; UINT32_MAX — измерений ещё нет
    uint32_t bw_lo;                 // Ограничение полосы по потерям, Q16.
    uint32_t bw_hi[2];              // Максимумы доставки прошлого и текущего периодов, Q16.
    uint32_t inflight_lo;           // Временный предел окна по потерям.
    uint32_t inflight_hi;           // Изученный верхний предел объёма в пути.
    uint32_t bw_latest;             // Пиковая доставка в раунде потерь, Q16.
    uint32_t inflight_latest;       // Максимум rs.delivered в том же раунде.
    uint32_t startup_queue_budget_us; // порог добавочного RTT, мкс; 0 отключает выход из STARTUP по задержке
    struct bbr_cwnd_snapshot cwnd_snapshot; // фактическая цепочка input→target→inflight model
    uint64_t bootstrap_limited_tb; // Начало непрерывной серии ACK при заполненном стартовом окне UDP.
    uint32_t startup_rtt_min_us;   // минимум достоверных RTT текущего ACK-раунда STARTUP; UINT32_MAX — измерений нет
    uint32_t startup_queue_us;     // Минимум прямой задержки в серии раундов UDP с очередью при разреженной подаче, 0 вне серии.
    uint32_t startup_peak_us;      // Максимальный RTT в bootstrap и начале разгона UDP.
    uint32_t startup_drop_us;      // Наибольшее измеренное снижение RTT от предшествующего пика за этот период.
    uint32_t diag_startup_slack_us; // Наибольший допуск разгона после проверки сигналов очереди и потерь.
    uint8_t diag_startup_deferred; // В этом разгоне откладывали проверку плато из-за джиттера.
    uint8_t  mode;                  // Режим bbr_mode.
    uint8_t  cycle_idx;             // Фаза bbr_bw_probe_cyc внутри PROBE_BW.
    uint16_t pacing_gain;           // Множитель скорости отправки, Q8.
    uint16_t cwnd_gain;             // Множитель BDP для целевого окна, Q8.
    uint32_t next_rtt_delivered;    // Порог prior_delivered для нового ACK-раунда, по модулю 2³².
    uint8_t  round_start     : 1;   // Этот ACK открыл очередной раунд.
    uint8_t  full_bw_reached : 1;   // Разгон завершён, в том числе по задержке или потерям.
    uint8_t  loss_in_round   : 1;   // Сигнал потери в раунде.
    uint8_t  loss_in_cycle   : 1;   // Сигнал потери в цикле пробы полосы.
    uint8_t  idle_restart    : 1;   // После простоя отложить плановый PROBE_RTT.
    uint8_t  try_fast_path   : 1;   // Можно сократить расчёты на ACK ограниченного приложением потока.
    uint8_t  bootstrap_pair_granted : 1; // Дополнительный фрагмент для измерительной пары уже разрешён.
    uint8_t  bootstrap_active : 1; // стартовая полоса ещё не заменена измерением
    uint8_t  initialized     : 1;   // Повторный init добавляет событие reset в историю.
    uint32_t loss_round_delivered;  // Граница отдельного раунда потерь по счётчику доставки.
    uint32_t bw_probe_up_cnt;       // Сколько подтверждённых байтов нужно для увеличения hi на байт в UP.
    uint32_t bw_probe_up_acks;      // Остаток подтверждённых байтов для роста hi.
    uint8_t  bw_probe_up_rounds;    // Показатель степени двойки для ускорения роста hi.
    uint8_t  bw_probe_samples   : 1; // Потери можно отнести к пробному увеличению нагрузки.
    uint8_t  prev_probe_too_high: 1; // Предыдущая проба вызвала перегрузку.
    uint8_t  stopped_risky_probe: 1; // Рост остановлен у ранее обнаруженного предела.
    uint8_t  rounds_since_probe;    // Счётчик раундов. В DOWN получает случайное смещение.
    uint32_t probe_wait_us;         // Пауза перед следующей пробой общего цикла.
    uint64_t cycle_mstamp_tb;       // Начало отсчёта времени фазы.
    uint32_t probe_rtt_min_us;     // короткий RTT-минимум, мкс; UINT32_MAX — измерений ещё нет
    uint64_t probe_rtt_min_stamp_tb; // время DATA, измерившего короткий минимум
    struct bbr_rtt_step rtt_step; // Щадящая проверка до перехода к полному осушению.
    uint64_t probe_rtt_last_done_tb; // время завершения последнего PROBE_RTT; не продлевает жизнь замера
    uint64_t probe_rtt_hold_deadline_tb; // Плановый конец удержания PROBE_RTT. До осушения равен 0.
    uint8_t  probe_rtt_round_done : 1; // После осушения получена граница ACK-раунда.
    uint32_t extra_acked[2];       // избыточно подтверждённые байты, без усечения на 64KiB
    uint32_t ack_epoch_acked;       // Подтверждённые байты текущей серии ACK.
    uint64_t ack_epoch_mstamp_tb;   // Начало серии для оценки агрегации ACK.
    uint8_t  extra_acked_win_idx  : 1; // Активная половина фильтра extra_acked.
    uint8_t  extra_acked_win_rtts : 5; // Раунды с начала активной половины.
    uint32_t prior_cwnd;            // Окно для восстановления после PROBE_RTT.
    uint8_t  init_cwnd     : 7;     // резерв модели без RTT в DATA-фрагментах; не стартовое окно линка
    uint8_t  full_bw_cnt   : 2;     // Раунды без достаточного роста полосы.
    uint8_t  ack_phase     : 3;     // Стадия обратной связи пробы, bbr_ack_phase.
    uint8_t  loss_events_in_round : 4; // Число ACK с потерями в STARTUP, до 15.
    uint32_t delivered;             // Сумма acked_line по модулю 2³², те же единицы, что у prior_delivered.
    uint32_t line_overhead;          // Средние дополнительные байты на DATA для перевода BDP в окно, 0 без учёта линии.
    uint32_t full_bw;               // Опорная скорость для проверки плато, Q16.
    uint64_t min_rtt_stamp_tb;     // метка короткого фильтра, принятая вместе с min_rtt_us; окно 10с
    uint8_t  loss_round_start : 1;  // Этот ACK открыл новый раунд потерь.
    uint8_t  full_bw_now      : 1;  // Плато обнаружено в текущей проверке.
    uint8_t  pad_unused       : 6; // Резерв битового поля.
    uint8_t  link_id;               // Локальный номер линка для трассировки.
    uint64_t now_tb;                // Тестовые часы. При нуле используется get_time_tb().
    bbr_cwnd_update_fn on_cwnd_update; // Наблюдатель результата bbr_main, NULL без подписки.
    void* cwnd_update_ctx;          // Аргумент on_cwnd_update.
    struct bbr_probe_diag diag_probe; // Статистика незавершённого UP или CRUISE_PROBE.
    struct bbr_rtt_diag diag_rtt;     // Текущая или последняя проверка minRTT на UDP.
    const char* diag_forward_rate_reason; // Причина отсутствия измерения RX на последнем ACK.
    const char* diag_wait;            // Условие, удержавшее UDP-пробу на текущем ACK.
    uint64_t diag_value, diag_limit;  // Измеренное значение и порог этого условия (единицы указывает причина).
    uint64_t diag_seq;                // Число событий за жизнь линка, включая переинициализацию.
    struct bbr_diag_event diag_history[BBR_DIAG_HISTORY]; // Слот события N (нумерация с 1): (N-1) % BBR_DIAG_HISTORY.
    uint8_t diag_reason, diag_signal_sources, diag_round_sources; // Только текущий ACK и раунд потерь.
    struct bbr_delivery_filter delivery_filter; // Оценка по временам приёмника UDP.
    struct bbr_passive_rtt passive; // Подтверждение minRTT по реакции на естественный рост объёма UDP DATA.
    struct bbr_udp_probe udp; // Не используется STCP и внешними транспортами.
};

/* Перед первым вызовом обнулить структуру. Запускает STARTUP, сбрасывает настройки и callback.
 * Сохраняет now_tb, link_id, номер и историю событий. После сброса восстановить настройку порога STARTUP. */
void bbr_init(struct bbr* bbr);

// Обновить фильтр пути по одному ACK UDP. Возвращает доставку в Б/с либо 0 без оценки.
// Вызывается внутри bbr_main или отдельно при стендовой замене регулятора.
uint32_t bbr_delivery_observe(struct bbr* bbr, const struct bbr_rate_sample* rs);

/* Нативный UDP. Учесть в момент tx_us принятую транспортом DATA стоимостью bytes байтов линии.
 * serial — физический link_serial. Повтор (retry) разрывает серию измерений. */
void bbr_passive_tx(struct bbr* bbr, uint64_t serial, uint64_t tx_us, uint32_t bytes, int retry);

/* На точном UDP ACK передать serial и tx_us той же попытки до bbr_main.
 * rtt_us=0 исключает недостоверную пару меток. rel_tt_us — знаковая разность peer_RX − local_TX.
 * marks — признаки BBR_FWD_* из ACK с добавлением BBR_FWD_LOSS при локальной потере. */
void bbr_passive_ack(struct bbr* bbr, uint64_t serial, uint64_t tx_us, uint32_t rtt_us, int64_t rel_tt_us, unsigned marks);

/* После init включить стартовый режим. udp_mss — размер DATA-фрагмента нативного UDP, 0 для других транспортов.
 * Через обязательные выходы возвращает начальные окно DATA и верхний темп отправки в B/s. */
void bbr_start_bootstrap(struct bbr* bbr, uint32_t udp_mss, uint32_t* cwnd_out, uint32_t* pacing_rate_out);

/* Обработать ACK rs и обновить входные/выходные cwnd_out (байты DATA) и pacing_rate_out (B/s).
 * mss > 0 — размер DATA-фрагмента, inflight_bytes — занятые байты пути после ACK.
 * is_cwnd_limited — отправитель упирался в окно до ACK. Все указатели обязательны.
 * При NULL или нулевом mss логирует ошибку и сохраняет выходные значения. */
void bbr_main(struct bbr* bbr, const struct bbr_rate_sample* rs,
              uint32_t* cwnd_out, uint32_t* pacing_rate_out,
              uint32_t mss, uint32_t inflight_bytes, int is_cwnd_limited);

/* Преобразовать расчётное окно и pacing в лимиты UDP. mss — DATA-фрагмент, window_limit — потолок конфига,
 * не менее BBR_UDP_CWND_MIN_BYTES. Модель не изменяется. */
struct bbr_udp_tx_limits bbr_udp_tx_limits(const struct bbr* bbr, uint32_t cwnd, uint32_t pacing,
                                          uint32_t mss, uint32_t window_limit);

/* Отметить потерю в раунде и цикле, прервать пассивный замер. Байты и источники накапливает ETCP. */
void bbr_note_loss(struct bbr* bbr);

/* Начать серию после паузы. Сбрасывает пассивный замер и серию ACK. BBR вызывает при выходе из bootstrap. */
void bbr_tx_start(struct bbr* bbr);

/* Вызвать по сроку пробы UDP или при отказе таймера. Срок проверяет ETCP.
 * 1 — проба отменена, применить возвращённые cwnd и pace. 0 — активной пробы нет, выходы сохранены. */
int bbr_udp_probe_expire(struct bbr* bbr, uint32_t* cwnd, uint32_t* pace);

#define BBR_FORWARD_REF_MIN_US 1000u
#define BBR_FORWARD_REF_MAX_US 2000000u

/* Опора фильтра очереди и FORWARD_REF, мкс. Короткий измеренный RTT округляем вверх только для фильтра.
 * Ноль, неизвестный RTT и значения выше диапазона дают 0 (опоры нет). */
static inline uint32_t bbr_forward_ref_us(uint32_t min_rtt_us) {
    if (!min_rtt_us || min_rtt_us > BBR_FORWARD_REF_MAX_US) return 0;
    return min_rtt_us < BBR_FORWARD_REF_MIN_US ? BBR_FORWARD_REF_MIN_US : min_rtt_us;
}

/* Период наблюдения прямого пути для текущего базового RTT, мкс. */
uint32_t bbr_forward_period_us(uint32_t rtt_us);

/* Масштаб порогов прямой очереди, мкс. Для нескольких DATA за окно учитывает нижнюю границу периода наблюдения. */
uint32_t bbr_forward_queue_scale_us(uint32_t rtt_us, int multiple_data);

/* Пороги одного окна прямого пути, мкс. clear_us — подтверждение осушения, jitter_limit_us — допустимый измеренный шум. */
struct bbr_forward_thresholds { uint32_t clear_us, jitter_limit_us; };

/* rtt_us — измеренный minRTT, scale_us — результат bbr_forward_queue_scale_us(), jitter_us — шум нижнего края окна. */
struct bbr_forward_thresholds bbr_forward_thresholds(uint32_t rtt_us, uint32_t scale_us, uint32_t jitter_us);

/* Текущая фаза для графика; NULL означает отсутствие BBR. */
enum bbr_diag_phase bbr_diagnostic_phase(const struct bbr* bbr);

/* Стабильные названия для лога и графика; неизвестный код даёт "unknown". */
const char* bbr_diag_phase_name(unsigned phase);
const char* bbr_diag_reason_name(unsigned reason);

/* Для лога и монитора. Буфер принадлежит возвращаемому значению. */
struct bbr_diag_text { char text[32]; };
/* Расшифровать маску BBR_FWD_*, например VALID+QUEUE. */
struct bbr_diag_text bbr_diag_marks(unsigned marks);

/* Показать diag_value или diag_limit последнего ACK как число либо маску флагов. Без причины ожидания — n/a. */
struct bbr_diag_text bbr_diag_wait_value(const struct bbr* bbr, uint64_t value);

/* Маска источников преобразуется в строку вроде RTO+GAP, пустая маска — "none". */
const char* bbr_diag_loss_name(unsigned sources);

#ifdef __cplusplus
}
#endif
