/* Систематический Reed–Solomon для UDP ETCP. DATA отправляются сразу, parity идёт следом.
 * Границы ответственности BBR, транспорта и STREAM описаны в etcp_bbr.h.
 * LOSS_REPORT заполняет ETCP_LINK.loss_history даже при выключенной защите. По маскам пропусков
 * и опозданий выбираем число проверочных пакетов. Описание измерений пути см. в etcp_connections.h.
 * RS_REPORT показывает результат уже отправленного блока защиты, включая DATA, которые восстановить не удалось.
 * Все вызовы с ETCP-объектами — в uasync; worker видит только данные задания. */
#ifndef ETCP_RS_H
#define ETCP_RS_H

#include <stdint.h>

struct ETCP_CONN;
struct ETCP_DGRAM;
struct ETCP_LINK;
struct ETCP_TX_ATTEMPT;
struct ETCP_LOSS_SAMPLE;
struct UTUN_INSTANCE;

#define ETCP_RS_HEADER_SIZE 14 // type, index, N, R, symbol_size:u16, base_serial:u64 (LE)
#define ETCP_RS_SYMBOL_HEADER_SIZE 8 // seq:u32, attempt:u16, payload_size:u16 (LE)
#define ETCP_RS_MIN_RTT_US 8000u // С этого RTT допускаем подбор при наличии потерь и бюджета.
#define ETCP_RS_MIN_K 8
#define ETCP_RS_MAX_K 128
#define ETCP_RS_RX_TTL_US 400000u // Срок ожидания символов и декодирования на приёмнике.
#define ETCP_RS_WIRE_CAP_PER_MILLE 625 // Верхний предел parity на 1000 DATA, независимо от RTT принимающей стороны.
#define ETCP_RS_MAX_R (ETCP_RS_MAX_K * ETCP_RS_WIRE_CAP_PER_MILLE / 1000)
#define ETCP_RS_REPAIR_PRICE 32 // Верхний предел затрат parity на одно восстановление.
#define ETCP_RS_REPAIR_TARGET_US 40000u // Цель ожидания нужной parity после потерянной DATA, без времени распространения.
#define ETCP_RS_COVER_PERCENT 99 // Минимальная доля от лучшего достижимого своевременного покрытия.
#define ETCP_RS_ADAPT_K 128
#define ETCP_RS_ADAPT_MIN_R 16
#define ETCP_RS_ADAPT_MAX_R 20
#define ETCP_RS_ADAPT_LEVELS (ETCP_RS_ADAPT_MAX_R - ETCP_RS_ADAPT_MIN_R + 1)

/* На соединении 0/0 означает High Speed без исходящего RS. В Low Latency max_k ограничивает число DATA
 * в группе, parity8 задаёт максимум проверочных символов на каждые 8 DATA. */
struct etcp_rs_limits { uint8_t max_k, parity8; };
#define ETCP_RS_DEFAULT_STREAM_K 64
#define ETCP_RS_DEFAULT_STREAM_PARITY8 3

static inline struct etcp_rs_limits etcp_rs_stream_default(void) {
    struct etcp_rs_limits limits = {ETCP_RS_DEFAULT_STREAM_K, ETCP_RS_DEFAULT_STREAM_PARITY8};
    return limits;
}

static inline int etcp_rs_limits_valid(struct etcp_rs_limits v) {
    return (v.max_k == 32 || v.max_k == 64 || v.max_k == 128) && v.parity8 >= 2 && v.parity8 <= 5;
}

/* Поток uasync. Применить пределы активных низколатентных выдач ко всем путям соседа.
 * При 0/0 сразу остановить кодирование и передачу parity. Приём, отчёты и модель BBR сохраняются. */
void etcp_rs_set_stream_limits(struct ETCP_CONN* conn, struct etcp_rs_limits limits);

/* Локальный предел на все исходящие пути. При limited=0 действует только политика эфира.
 * Нулевой бюджет с limited=1 запрещает новые блоки, сохраняя режим и историю потерь. */
struct etcp_rs_budget {
    uint32_t parity_Bps; // Предел проверочных пакетов в Б/с линии Ethernet.
    int limited;
};

struct etcp_rs_traffic {
    uint64_t fresh, retry, parity; // Первые DATA, повторы и проверочные пакеты в байтах линии на UDP.
    uint64_t fresh_data; // Объём тех же первых DATA без заголовков. В этих байтах измеряется очередь.
};

/* Последний свежий замер подтверждённой очереди на прямом пути. Нулевой ack_us означает отсутствие замера. */
struct etcp_forward_queue {
    uint64_t path_id, ack_us; // Поколение линка внутри соединения и метка ACK по часам пира.
    uint32_t epoch; // Сброс счётчиков пути разрывает последовательность наблюдений.
    uint32_t delay_us, jitter_us; // Превышение базы и шум нижнего края окна RX.
};

struct etcp_rs_snapshot {
    struct etcp_rs_traffic sent;
    struct etcp_forward_queue forward; // Путь с наибольшей достоверной добавкой. Разные пути не суммируются.
    uint64_t queued, retry_queued; // Не отправленные DATA и отдельно повторы, без ожидания ACK.
    uint64_t safe_Bps; // Сумма рабочих темпов UDP BBR с повторами и parity. 0 при неполных или устаревших данных.
    uint64_t reset_id, peer_reset_id; // Эпохи локального и встречного потока.
};

/* В потоке uasync получить согласованный снимок TX на момент now_us для действующего соединения. */
struct etcp_rs_snapshot etcp_rs_tx_snapshot(const struct ETCP_CONN* conn, uint64_t now_us);

/* Установить общий предел для следующих блоков в uasync. Существующий блок может закончить передачу. */
void etcp_rs_set_budget(struct ETCP_CONN* conn, struct etcp_rs_budget budget);

/* RTT и выбранный потолок для данного K без учёта темпа. 0 — размер не разрешён либо RS отключён. */
unsigned etcp_rs_parity_limit(uint32_t rtt_us, struct etcp_rs_limits limits, unsigned k);

/* Метка для завершения реального UDP send, base=0 для пакета без RS. */
struct etcp_rs_wire_tag { uint64_t base; uint8_t n, r; };

struct etcp_rs_profile {
    uint8_t k, r;        // 0/0 — обычный DATA.
    uint8_t base_r;      // Справочно: минимальный R для 95% восстановимых потерь данного K.
    uint32_t covered, eligible; // Восстановленные и все учитываемые потери при проигрывании фаз.
    uint32_t impossible; // Потери, не покрываемые даже максимальным допустимым R при данном K.
    uint32_t timely;     // Из covered успевают в целевое время по модели темпа передачи.
    uint32_t wait_us;    // Среднее время от пропущенного DATA до последнего нужного символа среди covered.
};

/* Накопительные счётчики наблюдаемого состояния RS-линка, обнуляются при полном reset. */
struct etcp_rs_diag {
    uint64_t tx_data, tx_parity, tx_partial; // Отправленные защищённые DATA и parity; незаконченные TX-пачки.
    uint64_t rx_restored;                  // Восстановленные DATA, принятые общим путём доставки/ACK.
    uint64_t rx_expired, rx_evicted;       // RX-пачки, не закончившиеся к дедлайну или до вытеснения.
    uint64_t rx_decode_failed;             // Пачки с ошибкой декодирования или запуска задания.
    uint64_t tx_complete, tx_wire_failed;  // Полностью отправленные пачки и ошибки реального UDP send символов.
    uint64_t reports, unrepairable, unknown, above20;
    uint64_t failed_data, suspensions, resumed; // Невосстановимые DATA, паузы из-за потерь и возобновления защиты.
    uint64_t paused_until_us; // До этого момента подбор запрещён. После паузы ждём свежую историю потерь.
    uint64_t profile_reports[ETCP_RS_ADAPT_LEVELS], profile_failed[ETCP_RS_ADAPT_LEVELS];
    uint64_t probe_needed[ETCP_RS_ADAPT_LEVELS]; // Сколько отчётов R=20 с данным минимальным R; всё <=16 в первом счётчике.
    uint64_t feedback_bytes;               // Объём метаданных исходящих RS_REPORT, включая запросы.
};

struct etcp_rs_block {
    uint64_t base;        // Физический номер первого DATA в поколении.
    uint16_t symbol_size; // Общая длина символа с виртуальными нулями.
    uint8_t index, n, r;  // [0,K) — DATA, [K,N) — parity.
};

/* Выбрать профиль по упорядоченным замерам. rtt_us задаёт потолок parity, slot_us — темп, budget_us — дедлайн.
 * 0 — успешно, в том числе с нулевым профилем при отсутствии экономически полезной защиты. */
int etcp_rs_choose(const struct ETCP_LOSS_SAMPLE* samples, unsigned count, uint32_t rtt_us, uint32_t slot_us, uint32_t budget_us,
                   struct etcp_rs_profile* profile);

/* Потолок parity на 1000 DATA по измеренному RTT. 0 — короткий RTT или замера ещё нет. */
unsigned etcp_rs_redundancy_per_mille(uint32_t rtt_us);

/* Дедлайн от первого успешно принятого транспортом DATA, в мкс. */
uint32_t etcp_rs_budget_us(const struct ETCP_LINK* link);

/* Линк поддерживает RS только при наличии собственного UDP endpoint. */
int etcp_rs_supported(const struct ETCP_LINK* link);

#ifdef ETCP_MULTIPATH_TEST
/* Только стенд. Один известный исход полностью отправленного блока. Время последней отправки в мкс.
 * failed — число DATA, для которых в отчёте не хватило символов. NULL отключает наблюдение. */
extern void (*etcp_rs_test_report)(const struct ETCP_LINK* link, uint64_t sent_us, unsigned k, unsigned r, unsigned failed);

/* Только стенд. Цель ожидания восстановления, мкс. Задать до запуска потоков. */
extern unsigned etcp_rs_test_target_us;
/* Только стенд. Минимальный процент от лучшего своевременного покрытия, 1..100. */
extern unsigned etcp_rs_test_cover_percent;

/* Только стенд. На свободном линке включить штатный кодек K=32 с r=1..12. Возвращает 0 или -1 при ошибке. */
int etcp_rs_test_fixed(struct ETCP_LINK* link, unsigned r);
#endif

/* Текущий профиль линка, включая оценку покрытия для диагностики. */
struct etcp_rs_profile etcp_rs_get_profile(const struct ETCP_LINK* link);

/* Снять счётчики RS в потоке uasync; для отсутствующего состояния возвращает нули. */
struct etcp_rs_diag etcp_rs_get_diag(const struct ETCP_LINK* link);

/* Запланировать пересчёт после нового замера, не блокируя сеть. */
void etcp_rs_history_changed(struct ETCP_LINK* link);

/* Подготовить метаданные DATA или parity, 0 — послать без RS. Подготовка не расходует индекс. */
int etcp_rs_data_block(struct ETCP_LINK* link, const struct ETCP_TX_ATTEMPT* attempt, unsigned payload_len,
                      unsigned max_symbol, struct etcp_rs_block* block);

unsigned etcp_rs_parity_size(struct ETCP_LINK* link);
void etcp_rs_write_parity(const struct ETCP_LINK* link, uint8_t* data);

void etcp_rs_write_data(const struct etcp_rs_block* block, uint8_t* data, uint32_t seq, uint16_t attempt,
                        const uint8_t* payload, uint16_t size);

/* Успешный send фиксирует DATA/parity. Обычный DATA закрывает несовместимую начатую пачку. */
void etcp_rs_tx_complete(const struct ETCP_DGRAM* dgram, const struct ETCP_TX_ATTEMPT* attempt, uint64_t now);

/* Отказ первого send отменяет ещё не начатую пачку. */
void etcp_rs_tx_reject(struct ETCP_LINK* link);

/* Разобрать секцию, включая ограничение длины по символу. 0 — короткая или неверная секция. */
int etcp_rs_parse(const uint8_t* data, unsigned size, struct etcp_rs_block* block);

/* Записать физический приход символа до ограничений окна сборки. */
void etcp_rs_note_symbol(struct ETCP_LINK* link, const struct etcp_rs_block* block);

/* Записать физическое завершение одного UDP send. Вызывается ровно один раз для успешно отправленного символа. */
void etcp_rs_wire_result(struct ETCP_LINK* link, struct etcp_rs_wire_tag tag, int error);

/* Для выбора ACK-only при отсутствии места в DATA. Не влияет на BBR. */
int etcp_rs_feedback_pending(const struct ETCP_LINK* link, uint64_t now, int overdue);

/* Записать снимок обратной связи в свободное место пакета, вернуть размер или 0. */
unsigned etcp_rs_feedback_write(const struct ETCP_LINK* link, uint8_t* data, unsigned room);

/* Снять отправленный префикс порций после принятия датаграммы транспортом. */
void etcp_rs_feedback_commit(struct ETCP_LINK* link, const uint8_t* data);

/* Проверить длину секции и применить запросы и отчёты. Возвращают длину либо 0. */
unsigned etcp_rs_feedback_size(const uint8_t* data, unsigned len);
unsigned etcp_rs_feedback_recv(struct ETCP_LINK* link, const uint8_t* data, unsigned len, uint64_t now);

/* Сохранить прошедший проверку символ; при K символах поставить недостающие DATA на восстановление. */
void etcp_rs_rx_block(struct ETCP_LINK* link, const struct etcp_rs_block* block, const uint8_t* symbol, unsigned length, uint64_t now);

/* Принять восстановленный символ через общую сборку DATA. 1 при поставленном ACK, иначе 0. */
int etcp_rs_deliver(struct ETCP_LINK* link, uint64_t serial, const uint8_t* symbol, unsigned size);

/* Проверить уже подтверждённое RS-восстановление для фильтра ожидающих GAP. */
int etcp_rs_recovered(const struct ETCP_LINK* link, uint64_t serial);

/* Очистить направление или весь линк. Старые завершения worker после reset не применяются. */
void etcp_rs_rx_reset(struct ETCP_LINK* link);
void etcp_rs_rx_generation(struct ETCP_LINK* link, uint32_t stream);
void etcp_rs_tx_generation(struct ETCP_LINK* link);
void etcp_rs_reset(struct ETCP_LINK* link);

/* Остановить задачи до закрытия линков и уничтожения uasync. */
void etcp_rs_instance_stop(struct UTUN_INSTANCE* inst);

#endif
