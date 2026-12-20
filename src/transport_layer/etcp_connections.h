/* etcp_connections — сокеты и физические линки прямого ETCP-соединения с пиром.
 * Принимает/отправляет пакеты, выполняет INIT, PING и подключает UDP/STCP-линки к общему ETCP_CONN.
 * Ядро создаёт сокеты через init_sockets/init_connections; NCD управляет линками к конкретным узлам.
 * Сервисы открывают транспорт через node_conn_direct.h, обмениваются данными через etcp_api.h или etcp_router.h.
 * Этот заголовок содержит внутренние структуры и API стека. Все операции — uasync-поток instance.
 * Сокет обслуживает несколько пиров. Линк соединяет один сокет с одним адресом пира.
 *
 * Разделение ответственности измерителей, BBR, ETCP, RS и STREAM см. в etcp_bbr.h.
 * Что измеряем на каждом UDP-пути (ETCP_LINK, время *_us в микросекундах)
 * • data_rtt_us — обычное время от отправки DATA до ответа за вычетом ожидания ACK у пира.
 *   data_jitter_us — насколько этот оборот обычно отклоняется от среднего. Нужен data_jitter_valid.
 * • ack_timing — когда отправили DATA, когда пир её принял и отправил ACK, когда получили ответ.
 *   По изменениям этих времён видно, в какую сторону выросла задержка. Часы узлов могут расходиться.
 * • peer_rx_paced_bytes и peer_rx_paced_time_us — сколько и к какому моменту принял пир.
 *   Для скорости приёма делим прирост байтов на прошедшее время. Включены повторы DATA, проверочные пакеты RS и обрамление Ethernet.
 * • forward_feedback — что пир видит по нашим DATA. delay_us — добавочная задержка сверх обычной,
 *   jitter_us — разброс этой оценки, missing и missing_p95 — число пропусков и верхняя граница обычного фона (95% окон).
 * • loss_history — отчёты пира для подбора защиты RS, по умолчанию по 128 попыток DATA. Сбор идёт и без защиты.
 *   Бит mask означает пропуск или слишком поздний приход. Повтор имеет свой номер. Пропущенный отчёт оставляет пробел.
 * • timeline.loss_rto — сколько попыток BBR списал по тайм-ауту, пока DATA ещё не подтверждена.
 *   Пакет при этом мог дойти. timeline.retries — число повторных отправок.
 * • В обратном направлении forward_rx измеряет задержку и пропуски у нас, data_history — скачки задержки соседних DATA,
 *   rx_order — как часто DATA обгоняют друг друга. Порядок прихода ACK этот счётчик не измеряет.
 * • У всего соединения ETCP_CONN.rx_ack_till показывает, до какого seq включительно пир подтвердил DATA без дыр по всем путям. */
#ifndef ETCP_CONNECTIONS_H
#define ETCP_CONNECTIONS_H

#ifdef __cplusplus
extern "C" {
#endif


#include "secure_channel.h"
#include "etcp_session.h"
#include "reality.h"
#include "utun_instance.h"
#include "etcp_bbr.h"
#include "../routing_layer/address_profile.h"
#include "../lib/socket_compat.h"
#include "../lib/ll_queue.h"
#include <stdint.h>
#include <stddef.h>

#define IP_UDP_OVERHEAD_V4 (20 + 8)            // IP(20)+UDP(8)
#define IP_UDP_OVERHEAD_V6 (40 + 8)            // IP(40)+UDP(8)
#define SC_ENCRYPT_OVERHEAD (ETCP_ENCRYPTED_HDR_SIZE + ETCP_SESSION_HEADER_SIZE + SC_NONCE_SIZE + SC_CRC32_SIZE + SC_TAG_SIZE)
#define UDP_SC_HDR_SIZE (SC_NONCE_SIZE + SC_TAG_SIZE + SC_CRC32_SIZE + 5)
#define ACK_REZERV 100// сколько байт резервировать под ack и прочие заголовки
#define WIRE_OVERHEAD(fam) ((fam) == AF_INET6 ? IP_UDP_OVERHEAD_V6 + SC_ENCRYPT_OVERHEAD : IP_UDP_OVERHEAD_V4 + SC_ENCRYPT_OVERHEAD)

#define INFLIGHT_LIM_MIN  BBR_UDP_CWND_MIN_BYTES      // Минимум настройки bbr_max_cwnd, не допуск DATA в полёт.
#define INFLIGHT_LIM_DEFAULT (8 * 1024 * 1024)      // bbr_max_cwnd по умолчанию, байт на линк.

/* Размеры Ethernet II без VLAN. ip_bytes включает IP и всё его содержимое.
 * Кадр занимает не менее 64 Б с FCS. На линии к нему добавляются преамбула с SFD и пауза IFG.
 * Время сериализации и скорость шейпера считаем по занятости линии, MTU остаётся размером IP. */
#define ETCP_ETHERNET_SLOT_OVERHEAD 20u
static inline uint32_t etcp_ethernet_frame_bytes(uint32_t ip_bytes) {
    return ip_bytes < 46 ? 64 : ip_bytes + 14 + 4;
}

static inline uint32_t etcp_ethernet_line_bytes(uint32_t ip_bytes) {
    return etcp_ethernet_frame_bytes(ip_bytes) + ETCP_ETHERNET_SLOT_OVERHEAD;
}

#define PACKET_DATA_SIZE        2048
// Wire-MTU кап: пакет на проводе не должен превышать 1500 (согласовано с TUN_MAX_PACKET_SIZE).
// PACKET_DATA_SIZE (2048) — это внутренний буфер аллокации/приёма, а не wire-MTU.
#define PACKET_DATA_MAX_MTU     1500
#define ETCP_PAYLOAD_HEADER_SIZE 15 // type + seq:u32 + attempt_no:u16 + link_serial:u64 (LE)
#define MAX_INFLIGHT_SIZE 16384 // Предел физического и логического окна по числу пакетов.
#define ETCP_LINK_ORDER_WINDOW 640 // Уникальные приходы DATA для оценки порядка и глубина ожидающих GAP.
#define ETCP_LINK_SEEN_WINDOW MAX_INFLIGHT_SIZE // Глубина дедупликации физических номеров DATA.
#define ETCP_LINK_REORDER_LIMIT 4
#define ETCP_LINK_MAX_GAP 32 // Максимум подряд пропущенных DATA для быстрого запроса.
#define ETCP_LINK_GENERATION_MAX 0xffffffu
#define ETCP_GAP_HEADER_SIZE 10 // type + first_link_serial:u64 LE + bitmap_len:u8
#define ETCP_GAP_BITMAP_SIZE (ETCP_LINK_ORDER_WINDOW / 8)
#define ETCP_GAP_MAX_SIZE (ETCP_GAP_HEADER_SIZE + ETCP_GAP_BITMAP_SIZE)
#define ETCP_GAP_HISTORY_SIZE 2 // Последние первичные GAP линка, от нового к старому.
#define ETCP_GAP_MAX_SENDS 4 // Лимит принятых транспортом отправок одного GAP, включая первичную.

/* Выборки для настройки избыточности Рида–Соломона. Размер окна согласован на обоих концах линка. */
#ifndef ETCP_LOSS_WINDOW_PACKETS
#define ETCP_LOSS_WINDOW_PACKETS 128
#endif
#ifndef ETCP_LOSS_HISTORY_SIZE
#define ETCP_LOSS_HISTORY_SIZE 128
#endif
#if ETCP_LOSS_WINDOW_PACKETS < 1 || ETCP_LOSS_WINDOW_PACKETS > 256 || ETCP_LOSS_HISTORY_SIZE < 1
#error Invalid ETCP loss sample dimensions
#endif
#define ETCP_LOSS_MASK_BYTES ((ETCP_LOSS_WINDOW_PACKETS + 7) / 8)
#define ETCP_LOSS_REPORT_HEADER_SIZE 10 // type + end_serial первого окна:u64 + count:u8
#define ETCP_LOSS_REPORT_ENTRY_SIZE (4 + ETCP_LOSS_MASK_BYTES) // lost:u16 + max_run:u16 (LE) + bitmap
// Запас normalizer: длина u16 + хотя бы 1 байт кодограммы; меньший MTU даёт нулевой/переполненный frag_size.
#define ETCP_MIN_UDP_MTU(fam) (WIRE_OVERHEAD(fam) + ETCP_PAYLOAD_HEADER_SIZE + ACK_REZERV + 3)
#define ETCP_ACK_ENTRY_SIZE      10 // seq:u32 + attempt_no:u16 + receiver_delay_us:u32; все числа LE
#define ETCP_MAX_PAYLOAD_SIZE   (PACKET_DATA_SIZE - ETCP_ACK_BASE_SIZE - ETCP_PAYLOAD_HEADER_SIZE)
#define ETCP_RFC791_MIN_MTU     576

// Типы кодограмм протокола
#define ETCP_INIT_REQUEST       0x02
#define ETCP_INIT_RESPONSE      0x03
#define ETCP_INIT_REQUEST_NOINIT    0x04
#define ETCP_INIT_RESPONSE_NOINIT   0x05
#define ETCP_PING               0x06
#define ETCP_PONG               0x07
#define ETCP_KEEPALIVE          0x08
#define ETCP_TCP_ADDRESS        0x0d  // STCP control: code + family(4/6) + observed IP(16), без порта

#define ETCP_PING_FLAG_WANT_RTT 0x01  // в PONG: хочу получить RTT от пингера
#define ETCP_PING_FLAG_SEND_RTT 0x02  // в PING: несу RTT для получателя
#define ETCP_PING_FLAG_OBSERVE 0x04   // PONG несёт фактически наблюдаемый IP:port
#define ETCP_PING_FLAG_ADDRESS_CHECK 0x08 // прямое входящее испытание endpoint
#define ETCP_PING_FLAG_NO_REPLY 0x10 // NAT-проба: результат через router, без автоматического UDP-ответа

// Адаптивный keepalive
#define KA_PERIOD_MIN_MS   200
#define KA_PERIOD_MAX_MS   10000
#define KA_TIMEOUT_MULT    10       /* timeout = period * mult */


#pragma pack(push, 1)
struct ETCP_DGRAM {// пакет (незашифрованный)
     struct ETCP_LINK* link;// откуда получена или куда отправялем
     uint16_t data_len;// длина data, включая открытый хвост; без timestamp/flag_up
     uint16_t noencrypt_len;// число байт (с конца) которые не надо шифровать. для передачи pubkey
     uint16_t line_bytes; // Занятость линии всего UDP-пакета, включая обрамление. 0 у других носителей.
     uint16_t payload_len; // Только DATA для окна. Шейпер UDP списывает line_bytes независимо от состава датаграммы.
     uint16_t rs_offset; // Смещение секции RS, 0 для обычного пакета.
     uint16_t rs_parity_bytes; // Проверочный символ с заголовком: оплачивается pacing, не занимает DATA-окно.
     struct ETCP_TX_ATTEMPT* attempt; // локальный резерв окна; complete снимает/фиксирует его после send
     uint8_t burst_packet; // Пакет создан измерительной серией; не зависит от последующей смены burst_active
     uint8_t ack_count; // Число ACK, снимаемых из головы ack_q только после принятия send
     uint16_t commit_gap; // Смещение нового снимка ожидающих GAP, 0 если нет. Очистить запросы после принятия send.
     uint8_t gap_repeat_mask; // Биты отправляемых записей истории GAP; учитывать после принятия send.
     uint8_t loss_report_count; // Готовые выборки из головы очереди линка; снять после принятия send.
     uint8_t commit_timestamp, commit_burst_response; // Подготовленные служебные секции
     uint32_t commit_forward_ref; // Опора RTT в подготовленной секции, мкс. 0 — секции нет.
     uint64_t path_check;           // Номер проверки, начать ожидание ответа только при принятии отправки.
     uint64_t path_echo;            // Номер ответа, снять с очереди только при принятии отправки.
     uint8_t ack_request:1; // Пакет содержит запрос границы окна, сбрасывается только после успешного send.
     uint8_t retry_probe:1; // Локальный признак адресного ACK_REQUEST вместо DATA. На проводе формат запроса общий.
     uint16_t ack_repeat_offset; // Смещение секции в data, 0 если её нет.
     uint16_t rs_feedback_offset; // Смещение снимка RS_REPORT, 0 если его нет.
     uint64_t ack_repeat_next, ack_repeat_end; // Следующая позиция и конец текущего обхода, фиксируются при принятии.
     uint64_t feedback_ordinal; // Порядковый номер исходящей сессионной UDP-датаграммы, 0 для других носителей.
     uint64_t received_us; // Чтение сокета: часы RX-полосы/burst, не RTT; 0 — синхронный драйвер без ранней метки.
     uint64_t udp_read_us; // Для истории DATA: метка recvfrom до очередей и расшифровки во всех UDP-драйверах.
     uint16_t timestamp;// timestamp отправляющего узла при отправке пакета
     uint8_t flag_up:1;// bit0 = up/down (recv_keepalive)
     uint8_t data[];// данные пакета (без timestamp)
};
#pragma pack(pop)

// Размер зашифрованного заголовка ETCP_DGRAM: timestamp(2) + flag_up(1).
#define ETCP_ENCRYPTED_HDR_SIZE (offsetof(struct ETCP_DGRAM, data) - offsetof(struct ETCP_DGRAM, timestamp))

// Базовый ACK: type, count, last_delivered_id:u32, rx_dup_count:u16, forward_marks:u8.
#define ETCP_ACK_MARKS_AT 8
#define ETCP_ACK_BASE_SIZE (ETCP_ACK_MARKS_AT + 1)
#define ETCP_ACK_FORWARD_MULTI_DATA 0x20 // Только с отчётом: минимум два DATA в завершённом окне задержки.
// COMPACT сохраняет все попытки и метки с точностью до мкс. Подходит только для смежных первых попыток DATA.
// После базы идут first_seq:u32 и count задержек:u16. RX point — bytes:u64, created_us:u64, age_us:u16.
// Пропуски, повторы, RS и долгие ожидания требуют полной записи. К DATA и parity добавляем максимум ACK.
// В отдельном ответе adaptive UDP сохраняем длинную непрерывную серию для компактной отправки,
// если сэкономленных байтов хватает на заголовки ещё одного ACK. Порядок записей сохраняется.
#define ETCP_ACK_COMPACT 0x40
#define ETCP_ACK_FIRST_SIZE 4
#define ETCP_ACK_DELAY_SIZE 2
#define ETCP_ACK_COMPACT_POINT_SIZE 18
#define ETCP_ACK_FORWARD_REPORT 0x80
#define ETCP_ACK_FORWARD_SIZE 6 // Отфильтрованные delay:u16 и jitter:u16 (TB), missing:u8, background:u8.
#define ETCP_ACK_RX_POINT_SIZE 24 // При count>0: байты линии:u64, RX socket time:u64, ACK snapshot time:u64 (LE, мкс).

#if ETCP_ACK_BASE_SIZE + ETCP_GAP_MAX_SIZE + 1 > ACK_REZERV
#error GAP, ACK base and ACK_REQUEST must fit ACK_REZERV
#endif

// Размер полной записи ACK без отчёта. Пустой ACK не содержит точки приёма.
static inline unsigned etcp_ack_section_size(uint8_t count) {
    return ETCP_ACK_BASE_SIZE + (unsigned)count * ETCP_ACK_ENTRY_SIZE + (count ? ETCP_ACK_RX_POINT_SIZE : 0);
}

// Размер от начала ACK до опционального отчёта. Для компактной группы count должен быть положительным.
static inline unsigned etcp_ack_compact_size(unsigned count) {
    return ETCP_ACK_BASE_SIZE + ETCP_ACK_FIRST_SIZE + count * ETCP_ACK_DELAY_SIZE + ETCP_ACK_COMPACT_POINT_SIZE;
}

// После проверки базовой длины. Включает точку приёма и опциональный отчёт.
static inline unsigned etcp_ack_wire_size(const uint8_t* data) {
    unsigned flags = data[ETCP_ACK_MARKS_AT];
    unsigned size = flags & ETCP_ACK_COMPACT ? etcp_ack_compact_size(data[1]) : etcp_ack_section_size(data[1]);
    return size + ((flags & ETCP_ACK_FORWARD_REPORT) ? ETCP_ACK_FORWARD_SIZE : 0);
}

struct etcp_ack_item {
    uint32_t seq;             // Номер подтверждаемой DATA.
    uint16_t attempt;         // Номер конкретной отправки этой DATA.
    uint32_t delay_us;        // Ожидание у пира либо служебная метка RS/недоступного времени.
};

struct etcp_ack_point {
    uint64_t bytes;           // Принятые DATA, parity и отдельные ACK до этой точки включительно, в байтах линии UDP.
    uint64_t time_us;         // Приём последнего DATA или parity на сокете пира.
    uint64_t created_us;      // Снимок группы ACK по тем же часам.
};

// Оба декодера вызываются после проверки etcp_ack_wire_size. Для записи требуется i < data[1].
// read_point обнуляет результат для пустого ACK. Возвращает 0 при некорректном компактном снимке, иначе 1.
struct etcp_ack_item etcp_ack_read_item(const uint8_t* data, unsigned i);
int etcp_ack_read_point(const uint8_t* data, struct etcp_ack_point* point);

/* Размер полной GAP-секции или 0 при неверном размере. */
static inline unsigned etcp_gap_section_size(const uint8_t* data, unsigned len) {
    if (len < ETCP_GAP_HEADER_SIZE || !data[9] || data[9] > ETCP_GAP_BITMAP_SIZE || len < ETCP_GAP_HEADER_SIZE + data[9])
        return 0;
    return ETCP_GAP_HEADER_SIZE + data[9];
}

/* Размер полной секции выборок или 0 при неполной/пустой секции. */
static inline unsigned etcp_loss_report_section_size(const uint8_t* data, unsigned len) {
    if (len < ETCP_LOSS_REPORT_HEADER_SIZE || !data[9]) return 0;
    unsigned size = ETCP_LOSS_REPORT_HEADER_SIZE + data[9] * ETCP_LOSS_REPORT_ENTRY_SIZE;
    return size <= len ? size : 0;
}

struct ETCP_LOSS_SAMPLE {
    uint64_t reported_us; // Когда получен отчёт, для срока годности статистики в GUI.
    uint64_t end_serial; // Последний физический номер окна, включая поколение и ID линка.
    uint16_t lost;       // Недошедшие и пришедшие после порога.
    uint16_t max_run;    // Наибольшая серия потерь внутри окна.
    uint8_t mask[ETCP_LOSS_MASK_BYTES]; // Бит i — потеря физического номера i от начала окна, младший бит первый.
};

struct ETCP_LOSS_RX; // Временные окна приёмника и готовые выборки до первой отправки.
struct ETCP_RX_LOSS_STATS; // Диагностическая классификация принятых, восстановленных и пропущенных DATA.
struct etcp_rs_link;

/* Снимок первичного GAP. Номера относятся к поколению в ETCP_LINK_ORDER.stream. */
struct ETCP_GAP_REPORT {
    uint32_t first; // Номер, соответствующий нулевому биту.
    uint8_t bytes;  // Длина bitmap, 0 — свободная запись.
    uint8_t sends;  // Число принятых транспортом передач, включая первичную.
    uint8_t bitmap[ETCP_GAP_BITMAP_SIZE];
};

/* Состояние приёма физических DATA текущего поколения удалённого линка. */
struct ETCP_LINK_ORDER {
    uint32_t stream;      // (поколение << 8) | ID линка; 0 до первого DATA.
    uint32_t highest;     // Наибольший полученный номер.
    uint16_t samples;     // Заполнение кольца по приходу, до ETCP_LINK_ORDER_WINDOW.
    uint16_t next_sample; // Позиция следующего прихода.
    uint16_t reordered;   // Число перестановок в кольце по приходу.
    uint16_t pending;     // Число ещё не отправленных запросов.
    uint64_t gap_due_us;  // Срок GAP для одного пропуска после паузы или группы при коротких обгонах. Ноль — сразу.
    uint8_t arrivals[ETCP_LINK_ORDER_WINDOW / 8]; // Биты перестановок по порядку прихода.
    uint8_t seen[ETCP_LINK_SEEN_WINDOW / 8]; // Кольцо принятых физических номеров modulo ETCP_LINK_SEEN_WINDOW.
    uint8_t gaps[ETCP_GAP_BITMAP_SIZE]; // Запросы в диапазоне [highest-640, highest), индекс modulo 640.
    struct ETCP_GAP_REPORT gap_history[ETCP_GAP_HISTORY_SIZE]; // Первичные GAP после принятия отправки.
};

/* Приёмник UDP: монотонная разность часов, фильтр задержки и фон подтверждённых пропусков. */
struct ETCP_FORWARD_RX {
    uint64_t serial, arrival_us; // Последний принятый номер и ранняя метка RX по местным часам.
    uint64_t epoch_us, window_start_us; // Начало отсчёта дрейфа и текущего окна минимума.
    uint64_t flags_us, last_gap_us, ref_at_us; // Закрытие окна, разрыв серии и приём опоры.
    int64_t offset_us, base_us; // Накопленная разность интервалов RX и TX и её базовый уровень.
    int64_t window_min_us, prior_min_us; // Минимум текущего окна и превышение базы в предыдущем.
    uint32_t ref_us, jitter_us, delay_us; // Опора RTT, шум минимумов и задержка сверх базы за последнее окно.
    uint32_t threshold_us, clear_us; // Пороги последнего завершённого окна прямой задержки.
    uint32_t time_reorders; // Сколько новых номеров DATA обработано с меткой RX старше последней принятой.
    uint64_t drift_us; // Допуск на расхождение часов при принятии решения в этом окне.
    uint16_t stamp, samples, ref_generation; // Последняя метка TX, размер текущего окна в DATA и поколение опоры.
    uint32_t tx_gap_us;           // Интервал двух соседних TX для различения редкой подачи и паузы.
    uint32_t last_period_us, last_window_us; // Штатный период и фактическая длительность завершённого окна.
    uint16_t last_samples;         // Число DATA, вошедших в минимум этого окна.
    uint8_t extending, last_extended; // Досбор минимума из-за шума в текущем и завершённом окнах.
    uint8_t multiple_data; // Плотность последнего завершённого окна, к которому относятся delay_us и jitter_us.
    uint8_t delay_high, delay_low, loss_high; // Серии окон с очередью, осушением и повышенными потерями.
    uint8_t flags; // Маска BBR_FWD_* до проверки давности в etcp_forward_marks.
    uint8_t loss_next, loss_count; // Следующая запись в кольце фоновых окон и его заполнение.
    uint8_t missing, missing_p95; // Пропуски без опоздавших DATA и p95 фона в пакетах.
    uint8_t baseline_loss[32]; // История пропусков. Порог max(3, p95 + 2) проверяем после 8 окон.
};

/* relTT (Relative Transit Time) — разность меток приёма и отправки DATA, включая смещение часов узлов.
 * Форма профиля определяется по изменениям relTT в порядке отправки. Несколько уровней relTT не доказывают смену маршрута. */
enum etcp_jitter_shape {
    ETCP_JITTER_UNKNOWN,   // Недостаточно соседних пар за последнюю секунду.
    ETCP_JITTER_LOW,       // Нет частых скачков, в том числе при плавном росте очереди.
    ETCP_JITTER_SPIKE,     // Редкий подъём с возвратом к обычной задержке.
    ETCP_JITTER_RANDOM,    // Частые скачки в обе стороны без устойчивого разделения уровней.
    ETCP_JITTER_LEVELS     // Регулярное чередование двух или более разнесённых уровней relTT.
};

/* История входящих физических UDP DATA. Для номера из диапазона [head-span+1, head]
 * слот равен serial % ETCP_DATA_HISTORY_SIZE. Бит present отличает пропуск от нулевых времён.
 * Массивы разделены, чтобы не платить за выравнивание каждой пары меток. */
#define ETCP_DATA_HISTORY_SIZE 16384u
#define ETCP_JITTER_SAMPLES 128u // Последние физические приходы, включая номера далеко позади head.
struct etcp_jitter_sample {
    uint32_t number; // Младшие 32 бита физического номера для поиска меток в истории.
    uint8_t pairs, up, down; // Завершённые этим приходом пары соседних TX и скачки relTT в обе стороны.
};
struct ETCP_DATA_HISTORY {
    uint64_t head, origin_us;       // Наибольший физический номер с поколением и начало местной шкалы RX.
    unsigned span;                 // Сколько последовательных номеров представляет кольцо, включая пропуски.
    uint16_t send_tb[ETCP_DATA_HISTORY_SIZE]; // Метка из DATA, шаг 100 мкс, по модулю 65536.
    int64_t receive_us[ETCP_DATA_HISTORY_SIZE]; // Время чтения сокета относительно origin_us.
    uint8_t present[ETCP_DATA_HISTORY_SIZE / 8];
    uint64_t report_us, sum_us;    // Начало текущего интервала и сумма модулей изменения задержки соседей.
    uint32_t pairs, late, too_old; // Завершённые пары, дозаполненные слоты и приходы до нижней границы.
    uint32_t last_pairs, last_jitter_us; // Последний отчёт. При last_pairs=0 оценка отсутствует.
    struct etcp_jitter_sample recent[ETCP_JITTER_SAMPLES]; // Номера DATA в порядке получения. Сами метки остаются в основном кольце.
    unsigned recent_next, recent_count; // Следующая запись и число действующих записей.
    uint64_t profile_us;           // Время последней оценки формы relTT по часам RX.
    unsigned profile_pending;      // Уникальные DATA после оценки, включая запоздавшие.
    enum etcp_jitter_shape shape;  // Характер изменений relTT на последних 128 приходах.
    uint32_t noise_us;             // P90 − P10 relTT при частых скачках, до 50 мс. Иначе 0.
    uint32_t lag_us, last_lag_us; // Максимум времени обгона соседом за текущий и предыдущий секундные отчёты.
    uint32_t reorder_us;           // P99 − P1 relTT для оценки времени обгона, максимум 100 мс.
    uint32_t spread_us;            // P90 − P10 по гистограмме до применения условий адаптации.
    uint16_t gap_ms;               // Наибольший разрыв внутри P10…P90 в корзинах по 1 мс.
    uint32_t profile_span_us;      // Размах времени приёма DATA в профиле. Вместе с profile_samples даёт плотность потока.
    uint16_t profile_samples, profile_pairs; // Число приходов и завершённых ими пар соседей в порядке TX.
    uint16_t jumps_up, jumps_down, crossings; // Скачки relTT в обе стороны и переходы между уровнями.
};

/* Последняя достоверная DATA/ACK-попытка: две пары монотонных часов, без предположения RTT/2.
 * peer_receive_us восстанавливается из общей метки ACK минус delay конкретного entry.
 * clock_us содержат неизвестное смещение часов: использовать их изменения, не абсолютную one-way задержку.
 * Постоянное смещение сокращается в разностях samples; дрейф часов и смена пути требуют отдельной модели. */
struct ETCP_ACK_TIMING {
    uint64_t attempt_id;           // (seq<<16)|номер; 0 — достоверного измерения ещё нет.
    uint64_t local_send_us;        // Принятие отправки DATA локальным транспортом.
    uint64_t peer_receive_us;      // Приём этого DATA ядром пира, после transport/crypto.
    uint64_t peer_ack_us;          // Общий снимок времени при сборке ACK, до transport/crypto отправки.
    uint64_t local_ack_us;         // Обработка ACK локальным ядром, после transport/crypto.
    int64_t forward_clock_us;      // relTT = peer_receive_us − local_send_us, включая смещение часов.
    int64_t backward_clock_us;     // local_ack_us-peer_ack_us: обратная задержка минус смещение часов.
};

/* Две соседние отправки с очередью дают оценку доставки даже между отдельными flight. */
struct ETCP_WINDOW_RX_POINT {
    uint64_t serial, bytes, receive_us; // Физическая попытка и её счётчик на часах получателя.
    uint64_t resume_until_us;           // Крайний срок следующей отправки с учётом уже поставленного таймера pacing.
    uint64_t sent_us;                   // Начало передачи первого DATA пары по локальным часам.
    uint32_t sent_bytes;                // Размер этого DATA для ограничения оценки фактическим темпом TX.
    uint32_t next_seq;                  // Следующий допустимый логический номер на этом пути.
    uint8_t source;                     // bbr_rx_source. Смена режима начинает новую пару.
};

/* Точки короткой серии UDP, обе с часами приёма DATA, не прихода ACK. */
struct ETCP_BOOTSTRAP_POINT {
    uint64_t send_us, receive_us;
    uint64_t bytes; // Счётчик пути либо размер подтверждённого DATA для пары в одном ACK
};

// INIT внутри шифрованного тела, до padding: запрос — 67 байт, ответ — 64 байта.
// Каждая сторона передаёт свою эпоху reset_id; смена известной эпохи подтверждается через etcp_session.
// В обоих направлениях до изменения состояния отклоняются link_id=0 и mtu<ETCP_MIN_UDP_MTU(family); mtu>1500 ограничивается.

// INIT REQUEST: client → server. До изменения транспорта проверить полноту тела и соответствие Ed25519 транспортному X25519; padding допустим.
struct ETCP_INIT_REQUEST_PKT {
    uint8_t  code;              // 0:  ETCP_INIT_REQUEST (0x02) или ETCP_INIT_REQUEST_NOINIT (0x04)
    uint8_t  ed25519_pubkey[SC_PUBKEY_SIZE];  // 1: канонический адрес отправителя
    uint8_t  reset_id[8];       // 33:  локальная эпоха потока клиента (big-endian)
    uint8_t  mtu[2];            // 41: client MTU (big-endian)
    uint8_t  keepalive[2];      // 43: keepalive interval (big-endian)
    uint8_t  recovery[2];       // 45: recovery interval/100 (big-endian)
    uint8_t  link_id;           // 47: client's local link id, 1..255
    uint8_t  socket_id;         // 48: client's socket id
    uint8_t  only_local;        // 49: client only_local flag
    uint8_t  type;              // 50: client socket type (CFG_SERVER_TYPE_*)
    uint8_t  src_ipv4[4];       // 51: client interface_addr IPv4 (big-endian, 0 if N/A)
    uint8_t  src_port[2];       // 55: client interface_addr port (big-endian)
    uint8_t  collision;         // 57: 1 = cross-connect, remote claims master
    uint8_t  device_type;       // 58: CLIENT_TYPE_SERVER/DESKTOP/MOBILE
    uint8_t  path_tag[8];       // 59: поколение и local_link_id отправителя (big-endian)
    uint8_t  init_seq[8];       // 67: ненулевой номер процедуры INIT, общий для её повторов (big-endian)
} __attribute__((packed));

#define ETCP_INIT_REQ_SIZE sizeof(struct ETCP_INIT_REQUEST_PKT)

// INIT RESPONSE: server → client, без timestamp/flag_up и padding.
// Полнота тела и соответствие ключей проверяются до изменения RX/эпохи/параметров линка.
struct ETCP_INIT_RESPONSE_PKT {
    uint8_t  code;              // 0:  ETCP_INIT_RESPONSE (0x03) или ETCP_INIT_RESPONSE_NOINIT (0x05)
    uint8_t  ed25519_pubkey[SC_PUBKEY_SIZE];  // 1: канонический адрес отправителя
    uint8_t  reset_id[8];       // 33:  локальная эпоха потока сервера (big-endian), не эхо запроса
    uint8_t  mtu[2];            // 41: server MTU (big-endian)
    uint8_t  link_id;           // 43: server's local link id, 1..255
    uint8_t  remote_socket_id;  // 44: ID серверного сокета, отправляющего ответ
    uint8_t  only_local;        // 45: server only_local flag
    uint8_t  type;              // 46: server socket type (CFG_SERVER_TYPE_*)
    uint8_t  peer_ipv4[4];      // 47: client's external NAT address (big-endian)
    uint8_t  peer_port[2];      // 51: client's external NAT port (big-endian)
    uint8_t  device_type;       // 53: CLIENT_TYPE_SERVER/DESKTOP/MOBILE
    uint8_t  keepalive[2];      // 54: server keepalive interval (big-endian)
    uint8_t  path_tag[8];       // 56: поколение и local_link_id отправителя (big-endian)
    uint8_t  request_epoch[8];  // 64: reset_id из запроса, защищает от ответа предыдущему экземпляру соединения
    uint8_t  init_seq[8];       // 72: номер процедуры из запроса, эхо без изменений
} __attribute__((packed));

#define ETCP_INIT_RESP_SIZE sizeof(struct ETCP_INIT_RESPONSE_PKT)

/* Проверить, был ли экземпляр линка уже удалён командой пира в этой эпохе. */
int etcp_peer_path_retired(const struct ETCP_CONN *conn, uint64_t epoch, uint64_t tag);

/* Обязательный заголовок UDP PING/PONG. После него идут size байт данных и padding.
 * ed25519 проверяется по X25519, которым аутентифицирован пакет. Числа в сетевом порядке. */
struct ETCP_PING_HDR {
    uint8_t code, flags;
    uint8_t ed25519[SC_PUBKEY_SIZE];
    uint8_t nonce[8], size[2];
};

typedef void (*etcp_ping_callback_t)(int success, uint16_t rtt, void* arg, uint64_t nonce,
                                      const uint8_t* resp_data, size_t resp_data_len);

struct PING_CONTEXT {
    struct PING_CONTEXT* next;
    struct UTUN_INSTANCE* instance;
    etcp_ping_callback_t cb;
    void* arg;
    uint64_t nonce;
    void* timeout_timer;
    uint64_t send_time;     // время отправки пинга в 0.1ms
    uint8_t peer_pubkey[SC_PUBKEY_SIZE];
    uint8_t socket_id;
    uint64_t socket_generation;
    struct sockaddr_storage peer_addr;
    uint8_t* user_data;
    size_t user_data_len;
};

#define LINK_ADDR_KEY_SIZE 19  // port(2) + addr(16) + family(1)

struct link_queue_entry {
    uint8_t key[LINK_ADDR_KEY_SIZE];
    struct ETCP_LINK* link;
};

// список активных подключений которые обслуживает сокет. каждый сокет может обслуживать много подключений
struct ETCP_SOCKET {
    struct ETCP_SOCKET* next;  // Linked list для всех соединений
    struct UTUN_INSTANCE* instance;
    char     name[MAX_CONN_NAME_LEN];
    socket_t fd;                        // UDP socket / TCP listen socket
    int      mtu;

    uint8_t  type;                      // CFG_SERVER_TYPE_*
    uint8_t  sock_id;                   // unique id (0-255) for NAT matching
    uint8_t  is_tcp;                    // 1=TCP (STCP), 0=UDP
    uint8_t  probe_only;                // вспомогательный UDP-порт наблюдателя, не транспорт NCD
    uint64_t generation;               // случайная эпоха endpoint; sock_id может переиспользоваться
    uint8_t  reality_enabled;           // 1=TCP-порт с REALITY-камуфляжем
    uint8_t  only_local;                // 1 = only local, no forwarding (UDP)
    uint32_t netif_index;               // для sin6_scope_id
#ifdef __ANDROID__
    uint64_t android_network; // Network.getNetworkHandle() для этого интерфейса, 0 — маршрут ОС.
#endif
    struct sockaddr_storage local_addr;
    struct sockaddr_storage interface_addr;
    struct sockaddr_storage nat_addr;

    // ── uasync handle (UDP read_cb / TCP accept_cb) ──
    void*    socket_id;

    // ── UDP-only ──
    struct ll_queue* links_queue;       // hash-очередь линков
    int      errorcode;
    size_t   pkt_format_errors;
    struct address_profile address_profile;
    uint32_t local_defaultroute_ip;     // auto-detected IPv4 (network byte order)
    uint8_t  local_defaultroute_ip6[16];
    struct   socks_udp* socks_udp;      // SOCKS5 UDP ASSOCIATE (NULL = напрямую)
    struct packet_socket* transport;   // Заимствованный fd обслуживают TX/RX; закрыть handle до fd.
};

#define LINK_STATE_HANDSHAKE 1
#define LINK_STATE_TRY_RECONNECT 2
#define LINK_STATE_CONNECTED 3

// Тип функции-перехватчика отправки UDP.
// etcp_udp_send вызывает hook вместо socket_sendto; SOCKS5-релей сокета имеет приоритет над hook.
struct ETCP_LINK;
typedef ssize_t (*etcp_udp_send_fn_t)(socket_t fd, const void* buf, size_t len,
                                       const struct sockaddr* addr, socklen_t addr_len,
                                       struct ETCP_LINK* link, void* context);

struct socks_udp;


// Три истёкших DATA могли принадлежать одной пачке. При наличии резерва сначала проверяем
// направление без остановки BBR. Эхо разрешает одну DATA, только её физический ACK возвращает путь.
struct etcp_path_check {
    uint64_t since_us;             // Начало проверки, 0 в обычном режиме.
    uint64_t through;              // Последний физический номер до проверки. Старые ACK не завершают её.
    uint64_t id;                   // Номер отправленного запроса, 0 вне ожидания эха.
    uint64_t due_us;               // Срок ответа или однократного допуска DATA. 0 — можно проверить при спросе.
    uint64_t trial;                // Физический номер пробной DATA, 0 пока она не принята транспортом.
    uint16_t full_size;            // После неудачной DATA проверять прохождение секций того же размера.
    uint8_t granted;               // Эхо получено, разрешена одна новая попытка.
    uint8_t misses;                // Последовательно истекшие адресные запросы, с насыщением.
};

// ETCP Link - одно динамическое соединение (один путь)
struct ETCP_LINK {
    struct ll_entry* link_queue_entry;  // элемент в socket->links_queue
    struct ETCP_LINK* next;         // Linked list подключений для ETCP_CONN (каждое подключение это child для ETCP_CONN)

    struct ETCP_CONN* etcp;         // подключение (parent)
    struct ETCP_SOCKET* conn;       // сокет через который работаем
    const struct etcp_link_codec* codec; /* Формат ETCP-пакетов, независимо от API драйвера. */
    struct etcp_link_io* io;        // Владеющий пакетный адаптер; закрывается до native-транспорта
    // Путь соединения
    struct sockaddr_storage remote_addr;    // Удалённый адрес
    uint64_t lan_generation;                // ненулевое поколение неподтверждённой LAN-пробы; 0 = обычный линк
    uint32_t lan_interface;                 // локальный интерфейс, через который подтверждён LAN-кандидат
    
    // Параметры соединения
    uint16_t mtu;                   // MTU общий
    uint16_t mtu_local;             // MTU локального узла
    uint16_t mtu_remote;            // MTU удаленного узла
    uint16_t keepalive_interval;    // Keepalive интервал (x1ms)
    uint32_t recovery_interval;     // recovery интервал (x0.1ms)
    uint8_t is_server;              // инициирует подключение клиент
    uint8_t initialized;            // Флаг инициализации (1=подтверждено или получен request)
    uint8_t require_known_node;     // Допуск только этого линка: штатный BLE=1, сокеты UTUN=0; общий ETCP_CONN политики не имеет.
    uint8_t peer_admitted;          // Положительный результат проверки после аутентифицированного handshake; сбрасывается при новом INIT.
    uint8_t closing;                // Close начат: повторный вход из callback игнорируется до окончательного free
    uint32_t active_users;          // Внутренние стеки конструктора/RX/событий; память закрытого линка живёт до выхода последнего
    uint8_t local_link_id;          // id моего линка
    uint64_t diagnostic_id;         // Неповторяющееся поколение внутри ETCP_CONN, независимо от local_link_id
    uint64_t diagnostic_wire_tx_bytes, diagnostic_wire_rx_bytes; // Lifetime ETCP-байты на границе пакетного драйвера
    uint64_t diagnostic_rx_repaired, diagnostic_rx_unrepaired; // Lifetime DATA-потери на приёме, не байты и не блоки RS.
    struct {
        uint64_t io_blocks, pacing_blocks, eligible, chosen; // Исход проверки DATA-кандидата внутри селектора, включая пробный выбор.
        uint64_t data_tx, retries, loss_rto, loss_gap, loss_rs, window_blocks; // Байты DATA TX, остальные — числа событий на этом пути.
        uint32_t epoch; // Меняется при сбросе DATA-счётчиков, чтобы сборщик начал новый интервал.
    } timeline;
    struct {
        uint64_t interval_start_us;    // Первый замер на этом линке. Может быть позже начала интервала соединения.
        uint64_t sample_us, pace_due_us; // Предыдущая проверка и срок разрешения шейпера.
        uint64_t acked_bytes, wire_bytes; // Снимки счётчиков на начало интервала.
        uint64_t io_us, cwnd_us, pacing_us, late_us, ready_us;
        uint64_t pacer_callbacks, pacer_late_us, pacer_max_late_us, pacer_due_with_data;
        unsigned flight_max;          // Пиковый занятый объём DATA между срезами.
        uint64_t lost_bytes;           // Потери попыток за интервал, включая ещё не переданные с ACK.
        uint32_t probes, accepted, rollbacks; // Начатые, подтверждённые и отменённые шаги UDP за интервал.
        uint32_t reported_reasons;     // Маска уже показанных частых решений BBR в этом интервале debug.
        uint8_t loss_sources;          // Источники потерь за интервал (RTO, GAP, RS).
        unsigned gate;                 // Состояние с очередью DATA на выходе из прохода TX
    } tx_report;
    uint8_t remote_link_id;         // id этого линка на peer (устанавливается в момент initialized)
    uint64_t path_tag, peer_path_tag; // Идентификаторы экземпляра линка для LINK_CLOSE, младший байт — ID.
    uint64_t peer_path_epoch;       // Эпоха пира при объявлении peer_path_tag.
    uint8_t policy_managed;         // Исходящий IP-линк, созданный по политике NCD.
    uint8_t policy_probe;           // Разрешить повтор INIT при рабочем резервном линке.
    uint8_t policy_retiring;        // Линк выведен из выбора DATA до завершения LINK_CLOSE.
    uint8_t policy_close_acked;     // Пир подтвердил завершение LINK_CLOSE.
    void *policy_close_timer;       // Дедлайн ожидания LINK_CLOSE_ACK без задержки DATA.
    uint8_t peer_close_pending;     // Пир запросил закрытие, ждём другого рабочего линка.
    uint8_t remote_socket_id;       // socket id peer
    uint8_t remote_only_local;      // only_local flag from peer
    int8_t init_peer_ip_match;      // UDP INIT: IPv4 интерфейса пира совпал с исходным IP (1), отличается (-1) или не передан (0).
    uint8_t remote_type;            // CFG_SERVER_TYPE_* (type of peer's socket)
    uint8_t recv_keepalive;         // Принимаем допустимые пакеты этого линка; INIT также обновляет RX и его deadline
    uint8_t remote_keepalive;       // Входной flag_up. Только новый INIT может изменить состояние обратного пути.
    uint8_t link_status;            // 1 - up, 0 - down (итоговый статус - если есть проблемы на любой стороне - линк down)
    uint8_t link_state;             // 0 - just init, 1 - handshake, 2 - try reconnect, 3 - connected
    
    // Состояние установки соединения (только для клиентов)
    void* init_timer;               // Таймер для повторов INIT (NULL=не подключается)
    uint16_t init_timeout;          // Интервал повторов INIT, x0.1 мс: от 500 (50 мс) до 50000 (5 с)
    uint16_t init_retry_count;      // Счетчик попыток
    uint64_t pending_init;          // Номер исходящего INIT до первого ответа. Ноль вне ожидания.
    uint64_t peer_init_seq;         // Последний принятый INIT на peer_path_epoch/peer_path_tag.
    uint8_t peer_init_reset;        // Исходный код ответа на повторный запрос этого номера.
    
//    uint64_t last_activity;         // Время последней активности
    uint64_t last_recv_local_time;  // x0.1 ms
    uint64_t rx_deadline_tb;        // конечный срок ожидания RX, включая объявленный сон
    void* rx_timeout_timer;        // проверка жизни независимо от отправки keepalive
    uint16_t last_recv_timestamp;
    uint8_t last_recv_updated; // =1 при обновлении timestamp, =0 при отправке (чтобы не дублировать отправки при отсутствии обновлений)

    uint64_t shaper_load_time_tb; // основной в 0.1 мс units
    uint64_t shaper_sub_nanotime; // sub 0-999999 для 0.1 нс - 0.1 мс
    uint8_t shaper_state;
    void* shaper_timer;
    struct ll_queue* attempts;      // Физические попытки, внутренний ключ (seq<<16)|attempt_no; ll.len учитывается в окне
    struct ll_queue* ack_q;         // ACK только DATA этого линка, тот же составной ключ
    struct ETCP_LINK_ORDER rx_order; // Окно перестановок и ожидающие GAP для входящего направления.
    uint64_t tx_link_serial;       // Последний принятый транспортом физический номер, 0 до первой отправки.
    struct ETCP_ACK_REPEAT_RX* ack_repeat_rx; // Ленивый архив только принятых транспортом обычных ACK.
    struct ETCP_ACK_REPEAT_TX* ack_repeat_tx; // Ленивый индекс активных физических попыток по номеру линка.
    uint64_t feedback_ordinal, feedback_floor; // Последний принятый транспортом ordinal и отсечка после сброса.
    struct {
        uint64_t ordinal;            // Номер принятой транспортом датаграммы, 0 для пустого слота.
        uint64_t sent_us;            // Фактическая отправка в UDP, мкс. До открытия архива время не требуется.
    } feedback_sent[4];             // Четыре последние успешные отправки, самая свежая справа.
    uint8_t ack_repeat_rx_disabled, ack_repeat_tx_warned; // Ограничить повтор ошибок выделения/переполнения на линке.
    struct ETCP_LOSS_RX* loss_rx;  // Ленивый учёт входящих DATA для отчёта, владелец — линк.
    struct ETCP_RX_LOSS_STATS* rx_loss_stats; // Лениво, независимо от отчётов об адаптации RS.
    uint8_t rx_loss_stats_unavailable; // Ошибка выделения памяти до смены поколения.
    uint8_t loss_rx_unavailable;   // После OOM состояние неполно, пропустить замеры этого поколения.
    struct ETCP_LOSS_SAMPLE loss_history[ETCP_LOSS_HISTORY_SIZE]; // Полученные от пира маски потерь наших DATA для подбора избыточности RS.
    unsigned loss_history_next;   // Следующий слот записи; отсутствие отчёта не сдвигает кольцо.
    unsigned loss_history_count;  // Число заполненных слотов.
    struct etcp_rs_link* rs;       // Ленивое состояние RS для UDP, владелец — линк.
    uint32_t rs_lifetime;          // Инвалидация асинхронных результатов при reset.
    uint64_t rs_last_symbol_us;    // Принятие последнего DATA или parity, для оценки темпа отправки символов.
    uint64_t rs_feedback_rx_incomplete; // Последний base, потерянный локальной диагностикой, а не сетью.
    uint32_t rs_slot_us;           // Сглаженный интервал символов без долгих простоев.
    uint8_t ack_reply_pending;      // срочный ACK: ответ till тем же путём либо fallback при OOM таймера; обходит ACK_DELAY
    uint8_t ack_group;              // Отправить обычный ACK при таком числе записей. 0 — только по времени или со встречными данными.
    uint16_t ack_hold_us;           // Предельное удержание новой записи. 0 — штатные ETCP_ACK_DELAY_US. Срочные ответы не ждут.
    void* retrans_timer;            // Одна проверка пути для RTO активных попыток и допуска отложенных повторов.
    uint64_t retrans_deadline_us;   // Срок назначенной проверки по get_time_us(), 0 без таймера.
    uint64_t retry_due_us;          // До этого срока повторы на данном пути ждут. 0 — разрешены с учётом окна и шейпера.
    uint32_t queued_retries;        // DATA в input_send_q, последняя принятая отправка которых была на этом пути.
    uint8_t retry_probe;            // Вместо следующего повтора проверить этот путь коротким ACK_REQUEST после retry_due_us.
    uint32_t data_rtt_us;           // Сглаженный RTT DATA->ACK этого пути; 0 до первого измерения
    uint32_t data_jitter_us;        // Сглаженное абсолютное отклонение собственного DATA RTT
    uint64_t data_rtt_sample_us;    // Монотонная метка последнего валидного DATA RTT, 0 до замера.
    uint32_t data_rto_floor_us;    // Нижний предел RTO по недавнему полному времени DATA→ACK на UDP, на data_rtt_sample_us.
    uint8_t data_jitter_valid;      // Есть как минимум два валидных RTT после сброса.
    uint32_t single_path_rto_min_us; // Нижний DATA RTO без другого UP-пути; BLE задаёт 1с, повторы — вдвое больше; 0 — обычный.
    uint8_t single_path_rto_active; // Последний применённый режим: нужен для переноса уже назначенного срока при смене UP-путей.
    uint8_t data_rto_streak;        // RTO без прогресса. Вне многопутевой проверки насыщается на трёх, внутри — на 255.
    struct etcp_path_check path_check; // Проверка своего направления при наличии другого пригодного пути.
    uint64_t path_echo;            // Запрос пира, ждёт ответа на этом линке. Независим от собственной проверки.
    uint64_t data_ack_us;          // Последнее физическое подтверждение действующей попытки, включая ACK_REPEAT.
    uint8_t tx_stalled;            // Подтверждённое молчание или штатная защита единственного пути.
    uint64_t tx_stalled_since_us;   // момент установки флага; снять его может ACK принятой после этого DATA-попытки

    uint32_t inflight_bytes;        // DATA-байты физических попыток этого линка, включая синхронный резерв send
    uint32_t inflight_packets;      // число таких пакетов
    uint32_t inflight_lim_bytes;    // фактический допуск DATA в байтах, включая целиком следующий фрагмент
    uint8_t cwnd_limited;           // DATA не поместился в окно; сохраняется до передачи этого факта BBR по ACK

    // statistics
    size_t encrypt_errors;
    size_t decrypt_errors;
    size_t send_errors;
    size_t recv_errors;
    size_t total_encrypted;
    size_t total_decrypted;
    uint8_t transport_key_ready, transport_key[SC_SESSION_KEY_SIZE]; // Последний опубликованный RX-снимок этого адреса.
    uint32_t total_retransmissions;
    uint64_t acked_bytes;               // подтверждённых байт на этом линке
    uint64_t acked_packets;             // подтверждённых пакетов на этом линке
    
    uint64_t timestamp_rtt_us;        // Время последнего измерения TIMESTAMP, 0 до первого ответа.
    uint8_t timestamp_jitter_valid;    // Получены два последовательных измерения RTT.
    uint16_t rtt_last;                 // Последний timestamp-RTT, 0.1мс (0 до измерения); нижняя граница RTT для RTO
    uint32_t jitter;                   // EWMA модуля изменения TIMESTAMP RTT, Q16 в тактах 100 мкс.
    uint32_t recv_dt_avg_tx;           // EWMA поправки TX timestamp, Q16 в единицах 0.1 мс, арифметика по модулю 2^32
    uint32_t recv_dt_avg_rx;           // EWMA поправки RX timestamp, тот же формат; используется для оценки rt_last

    uint16_t rel_tt_last;              // Оценка relTT до пира по TIMESTAMP с поправкой часов и базой 100 мс, шаг 0,1 мс.
    uint16_t rt_last;                // recv time (время доставки принятых пакетов)
    uint32_t bandwidth;              // Отображение pacing в Kbit/s (вверх); shaper использует точный bbr_pacing_rate
    
    // NAT address tracking (from INIT_RESPONSE)
    struct sockaddr_storage local_as_seen_by_peer; // только наш endpoint, наблюдаемый удалённым пиром
    uint32_t nat_changes_count;      // Counter of NAT address changes
    uint32_t nat_hits_count;         // Counter of NAT address matches (new init response with same IP:port)
    
    // Keepalive state
    void* keepalive_timer;           // Таймер обычного keepalive (только в normal-режиме)
    uint32_t keepalive_timeout;      // таймаут (ms)
    uint16_t ka_period_ms;           // текущий период отправки keepalive
    uint16_t ka_sleep_period_ms;     // период keepalive в спячке (мс; настройка клиента / ka_period_ms пира)
    uint8_t ka_my_sleeping;          // 1 = я объявил сон (standby)
    uint8_t ka_peer_sleeping;        // 1 = пир объявил сон
    uint8_t ka_sleep_acked;          // получен ACK моего анонса сна
    uint16_t ka_active_remaining;    // сколько до SLEEP-фазы (x0.1с), 0 = уже спим
    uint16_t ka_sleep_duration;      // длительность SLEEP-фазы (x0.1с)
    void* ka_sleep_announce_timer;   // таймер ретрая анонса спячки (ACTIVE-окно)
    uint8_t ka_announce_attempts;    // попыток анонса в текущем окне
    uint8_t ka_announce_max_attempts; // лимит попыток на окно (сколько влезет, но ≥ min)
    uint8_t ka_fail_count;           // кумулятивные провалы (сброс по ACK), ≥ KA_SLEEP_MAX_FAILS → down
    uint8_t pkt_sent_since_keepalive; // Флаг: был ли отправлен пакет с последнего keepalive тика
    uint32_t keepalive_sent_count;  // Счётчик отправленных keepalive
    uint32_t keepalive_recv_count;  // Счётчик полученных keepalive
    uint8_t peer_device_type;       // CLIENT_TYPE_* удалённой стороны (из handshake)
    uint16_t handshake_minsize;      // минимальный размер udp при handshake
    uint16_t handshake_maxsize;      // мax размер udp при handshake (выбирает рандом)

    // === Burst-измерение bandwidth ===
    // Sender-сторона
    uint16_t burst_id;              // монотонно возрастающий ID burst
    uint8_t  burst_active;          // 1 = burst в процессе отправки
    uint8_t  burst_seq;             // текущий номер пакета в burst (0..burst_count-1)
    uint8_t  burst_count;           // общее число пакетов в burst
    uint64_t burst_last_time_tb;    // время последнего burst (0.1ms), для MIN_BURST_INTERVAL
    void*    burst_resp_timer;      // таймер ожидания ответа на burst
    uint32_t burst_target_bdp;      // Диагностический wire-BDP серии; 0 при неизвестном RTT, не управляет BBR
    uint16_t burst_pkt_size;        // сохранённый размер пакета для вычисления BW

    // Receiver-сторона
    uint16_t burst_recv_id;         // ID отслеживаемого burst
    uint8_t  burst_recv_count;      // ожидаемое число пакетов в burst
    uint8_t  burst_recv_next_seq;   // следующий ожидаемый seq
    uint8_t  burst_recv_valid;      // 1 = порядок пакетов не нарушен
    uint8_t  burst_recv_received;   // сколько пакетов уже принято
    uint64_t burst_recv_times[16];  // время прихода каждого пакета (µs)
    uint16_t burst_recv_pkt_size;   // размер пакета из MEAS_TS (для ответа)
    uint8_t  burst_resp_pending;    // 1 = есть готовый ответ для piggyback
    uint32_t burst_resp_gap_avg;    // средний inter-packet gap (µs)
    uint32_t burst_resp_gap_min;    // минимальный inter-packet gap (µs)
    uint8_t  burst_resp_pkt_count;  // число пакетов в измерении
    uint8_t  burst_resp_valid;      // валидность измерения

    // === BBR congestion control ===
    struct bbr* bbr;                   // Модель пути, выделяется в link_create.
    struct adaptive_path* adaptive;    // Регулятор родного UDP. При сбросе пути забывает пробы, группы ACK и историю отправок.
    uint64_t    delivered_bytes;        // Сумма размеров попыток с точным ACK для измерения доставки.
    uint64_t    last_ack_time_us;       // время последней доставки/начала первого flight в микросекундах
    uint64_t    first_tx_time_us;       // начало интервала отправок, продвигается подтверждёнными попытками
    uint64_t    rx_payload_bytes;       // Принятые DATA с копиями без заголовков, для сравнения с timeline.data_tx.
    uint64_t    rx_data_bytes;          // Принятые DATA с копиями. На UDP в байтах линии, на других носителях в байтах DATA.
    uint64_t    rx_data_time_us;        // время последнего увеличения rx_data_bytes, локальные монотонные мкс; 0 — точки нет
    uint64_t    rx_parity_bytes;        // Байты линии проверочных пакетов RS, отдельно от DATA.
    uint64_t    rx_parity_time_us;      // Момент последнего приёма parity на этом пути, мкс. Ноль до первой секции.
    uint64_t    rx_feedback_bytes;     // Все отдельные ACK этого пути в байтах линии, без ACK в составе DATA и RS.
    uint64_t    rx_feedback_at_point;  // Из них до последнего DATA или parity. Более поздние попадут в следующую точку.
    uint64_t    peer_rx_paced_bytes;    // Принятые пиром DATA, parity и отдельные ACK на момент точки доставки.
    uint64_t    peer_rx_paced_time_us;  // часы получателя, не сравниваются с локальными; 0 — нет базы текущего flight
    struct ETCP_WINDOW_RX_POINT window_rx; // Точка пути для соседних оригинальных DATA при одном слоте или непрерывной очереди.
    struct ETCP_ACK_TIMING ack_timing; // Последний валидный ACK действующей попытки; старые/повторные ACK не заменяют его.
    struct ETCP_BOOTSTRAP_POINT bootstrap_rx, bootstrap_entry; // Кумулятивная точка RX и первый DATA в пачке ACK.
    uint64_t bootstrap_ack_us, bootstrap_tail; // Метка пачки и последний номер попытки для уточнения оценки в STARTUP.
    uint32_t    bbr_model_cwnd, bbr_model_pacing; // Модельные окно (Б) и темп (Б/с) UDP для следующего ACK.
    uint32_t    bbr_nominal_cwnd;            // Номинальный CWND UDP с нижней границей, не допуск DATA в полёт.
    uint32_t    bbr_pacing_rate;        // Точный pacing B/s; менять через set_pacing_rate для пересчёта долга/таймера
    uint32_t    bbr_lost_bytes_since_ack;     // Байты потерь до следующего точного ACK, максимум INT_MAX.
    uint8_t     bbr_loss_sources;       // маска источников этих потерь (bbr_loss_source)
    struct ETCP_FORWARD_RX forward_rx;  // Оценка прямого пути, общая шкала текущего физического потока.
    struct ETCP_DATA_HISTORY* data_history; // Выделяется на первом физическом UDP DATA.
    uint8_t data_history_unavailable; // Ошибка выделения памяти до сброса линка.
    uint64_t forward_ref_tx_us; // Срок очередной отправки опоры прямого пути.
    uint32_t forward_ref_sent_us; // Последняя успешно отправленная опора RTT. Существенное снижение передаём досрочно.
    uint64_t forward_feedback_serial, forward_feedback_ack_us; // Последний принятый номер и метка ACK пира для отбора свежих отчётов.
    struct bbr_forward_sample forward_feedback; // Отчёт пира о нашем TX. forward_rx измеряет противоположное направление.
    uint64_t forward_feedback_us; // Приём отчёта по местным часам. Ноль до первого свежего ACK с измерениями.
    uint64_t forward_timer_tb; // Абсолютный срок отката пробы, 0 без таймера.
    uint64_t forward_rebase_stamp_tb; // Один новый номер на осушенный PROBE_RTT.
    uint16_t forward_ref_generation; // Поколение передаваемой опоры FORWARD_REF.
    void* forward_timer;               // Возврат к подтверждённому pacing без ожидания ACK.

    etcp_udp_send_fn_t send_hook;    // Перехват прямого UDP; NULL = socket_sendto, SOCKS5 имеет приоритет
    void*              send_hook_ctx;
    void (*send_hook_release)(struct ETCP_LINK*, void*); // Необязательная отвязка ctx при close; три поля очищаются до вызова

    struct sockaddr_storage local_bound_addr; // локальный адрес к которому привязан линк (interface_addr на момент создания)
    uint8_t  is_tcp;                 // 1 = TCP транспорт (STCP)
    uint8_t  reality_set;            // 1 = link->reality валиден (реклама пира из BGP)
    struct reality_client_config reality;  // reality-параметры пира (для исходящего TCP)
    struct stcp_link *tcp_link;      // STCP линк (для TCP)
    void *tcp_reconnect_timer;       // таймер реконнекта (TCP клиент)
    uint32_t tcp_reconnect_delay_ms; // 0 после READY; ошибки: 1000, 2000, 4000, 8000, 16000, затем 30000 мс
};

// ── Внутренняя отправка пакетов ──

// Отправить UDP: SOCKS5 сокета, иначе send_hook, иначе socket_sendto. Возвращает число байт или -1.
ssize_t etcp_udp_send(struct ETCP_LINK* link, socket_t fd, const void* buf, size_t len,
                       const struct sockaddr* addr, socklen_t addr_len);

// ── Запуск транспорта ядра ──

// Создать listen-сокеты из [server]; при auto_sockets их создаёт отдельный модуль.
int init_sockets(struct UTUN_INSTANCE* instance);

// Подготовить listen-сокеты, NCD control и keepalive; исходящие запросы UTUN запускаются отдельно. 0/-1.
int init_connections(struct UTUN_INSTANCE* instance);

// Заменить транспорты [client] ядра и запросы работающего UTUN. clients=NULL закрывает все; новые готовятся до закрытия старых. 0/-1.
int init_client_connections(struct UTUN_INSTANCE* instance, struct CFG_CLIENT* clients);

// Открыть UTUN-запросы поверх настроенных транспортов ядра; группа уже создана. 0/-1, частичный запуск очищает leave_utun.
int client_connections_join_utun(struct UTUN_INSTANCE* instance);

// Закрыть только UTUN-запросы, сохраняя транспорты и повторы ядра; NULL допустим.
void client_connections_leave_utun(struct UTUN_INSTANCE* instance);

// Переприменить сохранённые endpoints к новым сокетам, включая bootstrap без подписанного NODEINFO; объединяет повторные события.
void client_connections_network_changed(struct UTUN_INSTANCE* instance);

// ── Сокеты UDP и TCP ──

#ifdef __ANDROID__
// Выбрать сеть sock для нового fd до bind/connect. Без заданной сети сохраняет маршрут ОС. 0 — успех, -1 — ошибка.
int etcp_android_bind_network(const struct ETCP_SOCKET* sock, socket_t fd);
#endif

// Создать UDP-сокет приёма/отправки из server; один сокет обслуживает линки нескольких пиров.
struct ETCP_SOCKET* etcp_socket_add(struct UTUN_INSTANCE* instance, struct CFG_SERVER* server);

// Закрыть UDP-сокет и все привязанные к нему линки, освободить ETCP_SOCKET.
void etcp_socket_remove(struct ETCP_SOCKET* conn);

/* Создать общие TX/RX при первом UDP/TCP endpoint; 0/-1, только uasync ядра. */
int etcp_transport_start(struct UTUN_INSTANCE* instance);

// TCP socket functions (uses unified ETCP_SOCKET with is_tcp=1)
struct ETCP_SOCKET* tcp_socket_add(struct UTUN_INSTANCE* instance, struct CFG_SERVER* server);

void tcp_socket_remove(struct ETCP_SOCKET* sock);

// Создаёт один серверный сокет (UDP или TCP) из CFG_SERVER. Линки не добавляет.
int etcp_create_server_socket(struct UTUN_INSTANCE* instance, struct CFG_SERVER* server, struct ETCP_SOCKET** out_sock);

struct stcp_link;
struct stcp_client;
/* Присоединить принятый STCP к ETCP. При отказе закрывает адаптер; новый conn удаляет только без других линков и NCD handles.
 * Callbacks могут передать conn другому владельцу или создать путь: отмена этого линка их не закрывает. */
void tcp_server_on_link(struct stcp_link *link, struct ETCP_SOCKET *tcp_sock);

// ── Создание, поиск и закрытие линков ──

/* Создать линк etcp через conn к remote_addr; conn=NULL выбирает исходящий TCP без bind, is_server задаёт роль.
 * Уведомляет о создании, для исходящего UDP запускает INIT. Ошибка/close из callback — NULL без живого линка.
 * Конструктор удерживает память до возврата; отмена сразу закрывает ресурсы. */
/* Добавить произвольный пакетный драйвер к conn с настроенным ключом пира.
 * require_known_node=1 проверяет известность ключа при handshake только этого пути; 0 — без CHAT-фильтра.
 * На канале используется защищённый ETCP INIT/DATA без IP-заголовков. OPEN драйвера ещё не UP ETCP.
 * Успех копирует API и забирает ctx; отказ оставляет ctx непривязанным у вызывающего.
 * Начальный handshake/callbacks отложены. Все операции — conn->instance->ua. */
struct packet_link_driver;
struct ETCP_LINK* etcp_link_add(struct ETCP_CONN* conn, const struct packet_link_driver* driver, int require_known_node);

struct ETCP_LINK* etcp_link_new(struct ETCP_CONN* etcp, struct ETCP_SOCKET* conn,
                                const struct sockaddr_storage* remote_addr, uint8_t is_server);

// Применить окно DATA new_lim>0 (байты), ограничить сверху max_inflight и разбудить отправитель.
// Минимум выбирает BBR; ноль отклоняется с логом без изменения окна. Неверный link игнорируется.
void etcp_link_update_inflight_lim(struct ETCP_LINK* link, uint32_t new_lim);

/* Снимает линк из списков и отменяет таймеры/STCP; handle сразу становится недействителен.
 * Память освобождается после выхода всех активных внутренних обработчиков, иначе до возврата.
 * Из callback его закрытия повторный close допустим; сохранять handle для последующих событий нельзя.
 * Callback может закрыть ETCP_CONN или соседний линк: вызывающий не должен хранить next через уведомление. */
void etcp_link_close(struct ETCP_LINK* link);

/* Внутренний release после active_users++: последний обработчик освобождает закрытый link.
 * Возврат не гарантирует сохранность указателя. Новых таймеров/выделений памяти нет. */
void etcp_link_release(struct ETCP_LINK* link);

/* Проверить после callback, что conn не закрывается и тот же link ещё в его списке.
 * Вызывающий удерживает conn через callbacks_running и link через active_users, исключая повторное использование адреса. */
int etcp_link_is_alive(struct ETCP_CONN* conn, struct ETCP_LINK* link);

//int etcp_input_cbk(struct packet_buffer* pkt, struct ETCP_SOCKET* conn);// получает расшифрованный пакет
int etcp_encrypt_send(struct ETCP_DGRAM* dgram);// зашифровывает и отправляет пакет

// find link by address
struct ETCP_LINK* etcp_link_find_by_addr(struct ETCP_SOCKET* e_sock, const struct sockaddr_storage* addr, int is_tcp);

// Выбор исходящего линка для collision INIT по принимающему сокету и адресу отправителя.
// Линк через другой локальный сокет не подходит. NULL — встречной попытки на этой паре нет.
struct ETCP_LINK* etcp_select_collision_link(struct ETCP_CONN* conn, struct ETCP_SOCKET* e_sock,
                                             const struct sockaddr_storage* addr);

// Выбрать свободный local_link_id в 1..255 циклически после last_assigned_link_id; 0 зарезервирован.
// Помечает ID имеющихся линков в битовой карте; возвращает ID или -1, если свободных нет.
int etcp_find_free_local_link_id(struct ETCP_CONN* etcp);

// ── Внутренние измерения пропускной способности ──
void etcp_link_burst_start(struct ETCP_LINK* link);

void etcp_link_burst_check(struct ETCP_LINK* link);

void etcp_link_burst_finish(struct ETCP_LINK* link);

// ── Внутренние переходы состояния и приём ──

void etcp_link_enter_init(struct ETCP_LINK *link);

void etcp_link_enter_reinit(struct ETCP_LINK *link);

/* Публикует готовность STCP и запускает согласование ETCP-сессии. Close из callback прекращает переход. */
void etcp_link_enter_ready_tcp(struct ETCP_LINK *link);

void etcp_tcp_link_start_connect(struct ETCP_LINK *link, struct sockaddr_storage *addr, uint16_t port);

/* Только исходящий TCP: закрывает текущий адаптер и ставит один backoff-таймер; повторный вызов его не сдвигает.
 * Ошибка таймера закрывает ETCP_CONN. Close линка/соединения отменяет попытку; READY сбрасывает backoff. */
void etcp_tcp_link_start_reconnect(struct ETCP_LINK *link);

/* Принять plaintext установленного линка: session/формат проверяются до соответствующей обработки RX.
 * pkt_len включает timestamp/flag_up; длина тела после этих трёх байт записывается в pkt->data_len.
 * 0 — pkt потреблён; ненулевой код — pkt остаётся вызывающему. RX/handshake callbacks могут запросить close;
 * callbacks_running удерживает teardown до выхода, сброс сессии прекращает обработку старого потока. */
int etcp_packet_decrypted(struct ETCP_SOCKET* e_sock, struct ETCP_DGRAM* pkt,
                           struct ETCP_LINK* link, size_t pkt_len);

// ── Пробы доступности и RTT ──

int etcp_send_ping(struct UTUN_INSTANCE* instance, const uint8_t* peer_pubkey_bin,
                   const struct sockaddr_storage* addr, int timeout_ms,
                   etcp_ping_callback_t cb, void* user_arg,
                   const uint8_t* user_data, size_t user_data_len);

/* Шлёт UDP PING на addr с peer_pubkey_bin, копируя user_data[user_data_len].
 * 0 — принят, callback позже по ответу/таймауту; <0 — ошибка без callback и без pending-записи.
 * Отмена/удаление сокета также не вызывает callback. flags: ETCP_PING_FLAG_SEND_RTT — данные содержат RTT для peer. */
int etcp_send_ping_to_socket(struct UTUN_INSTANCE* instance, struct ETCP_SOCKET* e_sock,
                               const uint8_t* peer_pubkey_bin, const struct sockaddr_storage* addr,
                               int timeout_ms, etcp_ping_callback_t cb, void* user_arg,
                               const uint8_t* user_data, size_t user_data_len,
                               uint8_t flags);

// Отмена без callback: вызывающий владеет arg и освобождает его после отмены.
void etcp_cancel_pings(struct UTUN_INSTANCE *instance, etcp_ping_callback_t callback, void *arg);

// TCP-ping: подключение к TCP-адресу peer + хендшейк с флагом PING. RTT меряется
// по хендшейку (send→response). cb вызывается один раз (success=1/rtt или success=0).
// out_cli (опционально) — возвращает хендл stcp_client для досрочной отмены (stcp_client_destroy).
int etcp_send_tcp_ping(struct UTUN_INSTANCE* instance, const uint8_t* peer_pubkey_bin,
                       const struct sockaddr_storage* addr, int timeout_ms,
                       etcp_ping_callback_t cb, void* user_arg,
                       struct stcp_client** out_cli, const struct reality_client_config *reality);

// ── Внутренний callback uasync ──

void etcp_connections_read_callback_socket(socket_t sock, void* arg);


#ifdef __cplusplus
}
#endif
#endif // ETCP_CONNECTIONS_H
