/* media_delivery_proto — wire-структуры и подкоманды доставки блоков медиа CHAT-группы.
 * Описывает запросы держателей, чанки, подтверждения наличия и репликацию между суперузлами.
 * Это формат payload сервиса router, без группового маршрутизационного заголовка; обработчики — media_delivery/download.
 * Сетевые данные требуют SIGNED|ENCRYPTED, control — SIGNED. Локальный узел и конечный peer должны быть
 * активными членами CHAT-группы (source=0, deleted=0, admitted=1); наличие общего ETCP не даёт доступа.
 * QUERY и передача блоков доступны обычным участникам; HAVE_BLOCK/PROCESSING принимает суперузел,
 * SYNC/CHANGED требуют роли суперузла с обеих сторон. Повторённый Ed25519 группы должен совпадать с адресом router.
 * Числа SYNC кодируются little endian; остальные packed-поля — native byte order текущего формата.
 * SERVE_REG/LEAVE меняют только вспомогательный served_nodes; текущий загрузчик их не посылает.
 * SERVE_ACK сейчас не отправляется, входящие SERVE_ACK/HAVE_BLOCK_ACK игнорируются; ожидания ACK и его retry нет. */
#ifndef MEDIA_DELIVERY_PROTO_H
#define MEDIA_DELIVERY_PROTO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include "../broadcast.h"

/* ── подкоманды (первый байт данных после etcp_router) ── */

enum {
    MEDIA_SUBCMD_PLAN_STATUS    = 0x25, // DGRAM, регистрация, прогресс и запрос смены входа.
    MEDIA_SUBCMD_PLAN           = 0x26, // DGRAM, адресный план свободных полос или замены.
    MEDIA_SUBCMD_RESERVE        = 0x1F, // DGRAM, запрос свободного слота и маски без DATA.
    MEDIA_SUBCMD_GRANTED        = 0x20, // DGRAM, точная маска и свежий идентификатор слота.
    MEDIA_SUBCMD_RELEASE        = 0x21, // DGRAM, снять ожидающий резерв по UUID.
    MEDIA_SUBCMD_SEED_PREPARE   = 0x22, // Автор → новый получатель перед первым DATA переноса.
    MEDIA_SUBCMD_SEED_READY     = 0x23, // DGRAM, новый получатель → прежний после записи продолжения.
    MEDIA_SUBCMD_SEED_COMMIT    = 0x24, // Автор → прежний получатель, надёжное подтверждение и дубль предложения.
    MEDIA_SUBCMD_SERVE_REG      = 0x01,  // вспомогательный учёт узла в served_nodes
    MEDIA_SUBCMD_SERVE_ACK      = 0x02,  // объявлен, но не отправляется; приём игнорируется
    MEDIA_SUBCMD_SERVE_LEAVE    = 0x03,  // удалить вспомогательную запись served_nodes
    MEDIA_SUBCMD_QUERY          = 0x04,  // req-узел→суперузел: кто имеет блоки?
    MEDIA_SUBCMD_QUERY_RESP     = 0x05,  // суперузел→req-узел: список узлов
    MEDIA_SUBCMD_HAVE_BLOCK     = 0x06,  // узел→суперузел: у меня есть блок
    MEDIA_SUBCMD_HAVE_BLOCK_ACK = 0x07,  // суперузел→узел: подтверждение приёма
    MEDIA_SUBCMD_SYNC_REQ       = 0x08,  // получатель→суперузел: страница после курсора
    MEDIA_SUBCMD_SYNC_RESP      = 0x09,  // суперузел→получатель: страница каталога
    MEDIA_SUBCMD_BLOCK_REQ      = 0x0A,  // req-узел→блок-холдер: дай блок
    MEDIA_SUBCMD_BLOCK_CHUNK    = 0x0B,  // блок-холдер→req-узел: чанк данных (до 8 КиБ)
    MEDIA_SUBCMD_BLOCK_DONE     = 0x0C,  // блок-холдер→req-узел: блок передан полностью
    MEDIA_SUBCMD_CANCEL         = 0x0D,  // req-узел→блок-холдер: отмена передачи блока
    MEDIA_SUBCMD_CHANGED        = 0x0E,  // суперузел→суперузел: каталог мог измениться (один байт)
    MEDIA_SUBCMD_BLOCK_OVERLOADED = 0x0F, // автор→req-узел: перегружен, попробуй позже
    MEDIA_SUBCMD_BLOCK_PROCESSING  = 0x10, // узел→суперузел: начал качать блок (status=processing)
    MEDIA_SUBCMD_BLOCK_RELAY_FULL  = 0x11, // relay-узел→req-узел: перегружен, вот список кому транслирую
    MEDIA_SUBCMD_DISCOVERY_OFFER   = 0x12, // держатель→запрашивающий: доступна полная копия
    MEDIA_SUBCMD_SLOT_READY        = 0x13, // Линейная выдача — 1 байт. Полосы — media_pkt_probe_reply без соседей.
    MEDIA_SUBCMD_SEED_HELP        = 0x19, // Автор → получатель ретранслятора, проверить автора одной полосы.
    MEDIA_SUBCMD_PATH_ALERT       = 0x1B, // Получатель → координатор, полоса встала.
    MEDIA_SUBCMD_PATH_QUERY       = 0x1C, // Координатор → сосед, запрос конкретной полосы.
    MEDIA_SUBCMD_PATH_STATE       = 0x1D, // Снимок пути без DATA.
    MEDIA_SUBCMD_PATH_GUIDE       = 0x1E, // Координатор → получатель, кандидат для CHECK.
    MEDIA_SUBCMD_SEED_CHILD       = 0x1A, // Ретранслятор → автор, получатель его полос появился, продвинулся или ушёл.
    MEDIA_SUBCMD_BRANCH           = 0x18, // Автор → суперузел, совет для CHECK по отдельному блоку.
    MEDIA_SUBCMD_STATUS           = 0x15, // Оперативный снимок участника, не реплицируется в SQL.
    MEDIA_SUBCMD_LANE_STORED      = 0x17, // Получатель → автор, конец полосы записан на диск.
    MEDIA_SUBCMD_SOURCES          = 0x16, // Подсказка вместе с продолжающейся передачей.
    MEDIA_SUBCMD_BLOCK_BAD         = 0x14, // получатель→держатель: подпись блока не сошлась
};

/* ── ответные статусы ── */

#define MEDIA_ERR_NOT_SUPERNODE 0xFE /* Объявлен, в текущих ответах не используется. */

/* Один QUERY — одна полная пачка результатов, включая блоки без держателей.
 * Группу и end-to-end отправителя задаёт router. Пределы общие для обеих сторон. */
#define MEDIA_QUERY_MAX_BLOCKS 32
#define MEDIA_QUERY_MAX_HOLDERS 4
#define MD_MAX_RELAY_DOWNSTREAM 5
#define MEDIA_QUERY_OK 0
#define MEDIA_QUERY_DB_ERROR 1

/* Каждая попытка BLOCK_REQ получает новый UUID; все ответы/CANCEL повторяют его.
 * Группа и отправитель берутся только из router. Внутри каждой выбранной полосы байты идут строго по порядку.
 * DONE подтверждает конец передачи; подпись берётся из метаданных сообщения, а не из ответа держателя. */
#define MEDIA_BLOCK_DATA_MAX 8192
#define MEDIA_BLOCK_SIZE_MAX (25U * 1024U * 1024U)
#define MEDIA_PIECE_BYTES 4096U
#define MEDIA_LANES 8U
#define MEDIA_STRIDE (MEDIA_LANES * MEDIA_PIECE_BYTES)
#define MEDIA_WINDOW_MAX (4U * 1024 * 1024)
#define MEDIA_BLOCK_MASK 13
#define MEDIA_BLOCK_OK 0
#define MEDIA_BLOCK_UNAVAILABLE 1
#define MEDIA_BLOCK_READY 3 // Ответ на проверку доступности, без DATA.
#define MEDIA_BLOCK_GAP 2 // Узел раздаёт другой участок растущего блока.

/* Репликация положительных объявлений, не снимок удалённой файловой системы.
 * Группа/источник — только router; обе стороны должны быть суперузлами этой CHAT-группы.
 * Все числа SYNC — little endian. ID ограничены INT64_MAX; epoch/UUID — непрозрачные 16 байт.
 * Новый запрос имеет новый UUID; timeout повторяет тот же запрос. Ответ принимается только
 * для текущего UUID. Эпоха сохраняется в БД источника и меняется при пересоздании каталога.
 * При несовпадении ожидаемой эпохи источник читает с нуля. OK применяется вместе с RX-курсором
 * одной транзакцией. CHANGED — подсказка; периодический SYNC восстанавливает потерянные подсказки. */
#define MEDIA_SYNC_MAX_ENTRIES 12 /* Подписанные строки: 53 + 12*141 = 1745 байт. */
#define MEDIA_SYNC_OK 0
#define MEDIA_SYNC_DB_ERROR 1
#define MEDIA_SYNC_CURSOR_INVALID 2

/* ── packed-структуры пакетов ── */

#pragma pack(push, 1)

struct media_pkt_serve_reg {
    uint8_t  subcmd;       // MEDIA_SUBCMD_SERVE_REG
    uint8_t group_ed[32];
};

struct media_pkt_serve_ack {
    uint8_t  subcmd;       // MEDIA_SUBCMD_SERVE_ACK
    uint8_t group_ed[32];
    uint8_t  status;       // 0=OK
};

struct media_pkt_serve_leave {
    uint8_t  subcmd;       // MEDIA_SUBCMD_SERVE_LEAVE
    uint8_t group_ed[32];
};

struct media_pkt_branch {
    uint8_t subcmd;       // MEDIA_SUBCMD_BRANCH
    uint8_t media_id[16]; // Файл и блок внутри группы router.
    uint8_t block_id[16];
    uint8_t peer[32];     // Получатель первой выдачи, ключ Ed25519.
    uint8_t lanes;        // Назначенные полосы, не подтверждение получения.
};

struct media_pkt_query {
    uint8_t  subcmd;       // MEDIA_SUBCMD_QUERY
    uint8_t  media_id[16];
    uint8_t  request_id[16]; // Новый случайный UUID для каждой попытки; не средство аутентификации.
    uint16_t num_blocks;    // 1..MEDIA_QUERY_MAX_BLOCKS
    uint32_t seek;         // Бит i разрешает знакомство с соседями по CHECK для i-го блока пачки.
    // далее: block_ids[num_blocks * 16]
};

/* MDF2: за заголовком идут count пар в порядке битов ответа и подпись Ed25519
 * заголовка со всеми парами. UUID совпадает с UUID broadcast. */
struct media_discovery_request {
    uint8_t tag[4];          // Идентификатор формата.
    uint8_t group_ed[32];    // Ключ группы.
    uint8_t requester[32];   // Кому адресовать ответ.
    uint8_t request_id[16];  // Новый UUID каждой пачки.
    uint8_t count;           // Число файлов, от 1 до MEDIA_DISCOVERY_MAX_FILES.
};

struct media_discovery_item {
    uint8_t media_id[16];     // Вложение внутри группы.
    uint8_t content_hash[32]; // SHA-256 именно запрошенной копии.
};

#define MEDIA_DISCOVERY_MAX_FILES ((BROADCAST_MAX_DATA - sizeof(struct media_discovery_request) - 64) / sizeof(struct media_discovery_item))

/* Подписанный router сообщает ключ держателя. Бит i%8 байта i/8 означает
 * наличие полной копии файла i. Неиспользованные биты всегда нулевые. */
struct media_pkt_discovery_offer {
    uint8_t subcmd;           // MEDIA_SUBCMD_DISCOVERY_OFFER.
    uint8_t request_id[16];   // UUID исходной пачки.
    uint8_t available[(MEDIA_DISCOVERY_MAX_FILES + 7) / 8]; // Маска доступных файлов.
};

#define MEDIA_QUERY_HDR_SIZE  (sizeof(struct media_pkt_query))  // 39

struct media_pkt_query_resp_entry {
    uint8_t  block_id[16];
    uint8_t  num_holders;  // 0..MEDIA_QUERY_MAX_HOLDERS; ноль — держатели не найдены.
    uint8_t hints;         // Бит i означает непроверенного соседа. Сначала CHECK.
    uint8_t lanes[MEDIA_QUERY_MAX_HOLDERS]; // Подсказка по полосам. Ноль означает неизвестную маску.
    uint8_t holders[MEDIA_QUERY_MAX_HOLDERS][32]; // Уникальные Ed25519; неиспользуемые слоты нулевые.
};

struct media_pkt_query_resp {
    uint8_t  subcmd;       // MEDIA_SUBCMD_QUERY_RESP
    uint8_t  media_id[16];
    uint8_t  request_id[16]; // Точное эхо QUERY, включая ответ с ошибкой.
    uint8_t  status;        // MEDIA_QUERY_OK / MEDIA_QUERY_DB_ERROR
    uint16_t num_blocks;    // OK: столько же, сколько в QUERY; ошибка: 0.
    // Далее результаты всех блоков в порядке запроса; частичных успешных ответов нет.
};

#define MEDIA_QUERY_RESP_HDR_SIZE (sizeof(struct media_pkt_query_resp))  // 36; максимум с записями — 4836 байт.

struct media_pkt_have_block {
    uint8_t  subcmd;       // MEDIA_SUBCMD_HAVE_BLOCK
    uint8_t group_ed[32];
    uint8_t  media_id[16];
    uint8_t  block_id[16];
    uint32_t chunk;
    int64_t  timestamp;    // unix epoch
    uint64_t version;      // Сохранённая версия объявления держателя, 1..INT64_MAX.
    uint8_t signature[64]; // Подпись держателя, сохраняется при репликации S.
};

#define MEDIA_HAVE_BLOCK_SIZE (sizeof(struct media_pkt_have_block))

struct media_pkt_have_block_ack {
    uint8_t  subcmd;       // MEDIA_SUBCMD_HAVE_BLOCK_ACK
    uint8_t  media_id[16];
    uint8_t  block_id[16];
    uint8_t  status;       // 0=сохранено изменение, 1=повтор/старое объявление, 2=ошибка БД.
};

struct media_pkt_sync_req {
    uint8_t subcmd;             // MEDIA_SUBCMD_SYNC_REQ
    uint8_t request_id[16];     // UUID текущего запроса страницы.
    uint8_t source_epoch[16];   // Ожидаемая эпоха источника; нули для первого запроса.
    uint64_t after_id;          // Уже атомарно сохранённый RX-курсор.
};

struct media_pkt_sync_entry {
    uint64_t id;                // ID строки у источника, строго возрастают в странице.
    uint8_t block_id[16];
    uint8_t holder[32];         // Ed25519 держателя; уникален с block_id внутри группы.
    uint32_t chunk;             // Неизменяемый номер блока.
    int64_t timestamp;          // Unix-время объявления, неотрицательное.
    uint8_t status;             // 0=PROCESSING, 1=COMPLETE; COMPLETE имеет приоритет.
    uint64_t version;           // Версия самого держателя, не ID посредника.
    uint8_t signature[64];      // Подпись holder над group и всеми полями кроме id.
};

struct media_pkt_sync_resp {
    uint8_t subcmd;             // MEDIA_SUBCMD_SYNC_RESP
    uint8_t request_id[16];     // Точное эхо UUID запроса.
    uint8_t status;             // MEDIA_SYNC_*; ошибка не продвигает курсор, записей нет.
    uint8_t source_epoch[16];
    uint64_t from_id;           // after_id запроса при совпадении эпох, иначе 0.
    uint64_t next_id;           // При more — последний ID страницы; иначе верхняя граница снимка.
    uint8_t more;               // 0/1; 1 требует полной страницы MEDIA_SYNC_MAX_ENTRIES.
    uint16_t num_entries;       // 0..MEDIA_SYNC_MAX_ENTRIES; далее media_pkt_sync_entry[num_entries].
};

#define MEDIA_SYNC_REQ_SIZE sizeof(struct media_pkt_sync_req)       // 41
#define MEDIA_SYNC_RESP_HDR_SIZE sizeof(struct media_pkt_sync_resp) // 53
#define MEDIA_SYNC_PACKET_MAX (MEDIA_SYNC_RESP_HDR_SIZE + MEDIA_SYNC_MAX_ENTRIES * sizeof(struct media_pkt_sync_entry)) // 1745

struct media_pkt_status {
    uint8_t subcmd, media_id[16], blocks;  // 1..100, номер бита равен chunk.
    uint8_t active[MEDIA_BLOCK_MASK], partial[MEDIA_BLOCK_MASK], ready[MEDIA_BLOCK_MASK];
};

/* Как поставщик может сузить маску. Согласование касается только запрошенных
 * полос, дополнительно менять их позиции или резервировать их по CHECK нельзя. */
enum media_grant {
    MEDIA_GRANT_EXACT,  // Запрос всей маски, в том числе при переносе и сравнении.
    MEDIA_GRANT_FREE,   // Свободная полоса или смежная пара.
    MEDIA_GRANT_REPAIR, // После безуспешного поиска допустима повторная выдача.
    MEDIA_GRANT_GUIDED, // Одна полоса вне квоты, по проверенному назначению координатора.
    MEDIA_GRANT_PLAN    // Предварительный резерв по уже подтверждённому входу, в обычной квоте.
};

/* CHECK не занимает слот. Для DATA нужен подтверждённый слот и готовность обеих сторон. */
enum media_block_check {
    MEDIA_REQUEST_DATA,
    MEDIA_CHECK,         // Быстрый ответ по текущим префиксам.
    MEDIA_CHECK_AUTHOR   // У автора при пустой карте проверить опубликованный файл в индексе.
};

struct media_pkt_block_req {
    uint8_t  subcmd;       // BLOCK_REQ, RESERVE или GRANTED
    uint8_t  media_id[16];
    uint8_t  block_id[16];
    uint8_t  transfer_id[16]; // UUID попытки; одинаков только при дублировании запроса.
    uint32_t chunk;
    uint8_t lanes;               // Бит i запрашивает части i, i+8, ... Ноль для линейной передачи.
    uint32_t from[MEDIA_LANES];  // Пропустить столько байтов внутри каждой выбранной полосы.
    uint8_t first;               // С какой полосы начать круговой обход.
    uint8_t check;               // enum media_block_check.
    uint8_t negotiate;           // enum media_grant. При сокращении маски отправляем SOURCES до DATA.
    uint32_t seed_move;          // Из READY только для точного REQ переноса первой выдачи. Иначе 0.
    uint8_t  slot[16]; // UUID поставщика. Ноль для CHECK и RESERVE, обязателен для DATA.
    uint8_t  start_offset[4]; // LE; позиция внутри блока, строго меньше размера блока.
};

#define MEDIA_BLOCK_REQ_SIZE (sizeof(struct media_pkt_block_req))

static inline uint32_t media_block_req_offset(const struct media_pkt_block_req* req) {
    const uint8_t* b = req->start_offset;
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static inline void media_block_req_set_offset(struct media_pkt_block_req* req, uint32_t offset) {
    for (unsigned i = 0; i < 4; i++) req->start_offset[i] = (uint8_t)(offset >> (8 * i));
}

/* Свежий прогресс полосы. Время UTC в миллисекундах, без жёстких сравнений
 * часов разных систем. У источника с диска вместо приёма отмечаем отправку. */
#define MEDIA_PATH_HOPS 16
#define MEDIA_HOP_MS      0x03ffu
#define MEDIA_HOP_LOCAL   0x0400u // Нет коррекции NTP.
#define MEDIA_HOP_ORIGIN  0x0800u // Отправка с диска без истории приёма.
#define MEDIA_HOP_SLOTS   12      // Старшие 4 бита — свободные слоты в момент постановки в router.
#define MEDIA_HOP_PARTS   0x03ffu // До 800 частей в полосе блока 25 МиБ.
#define MEDIA_HOP_USED    10      // Число занятых слотов, 0..15.
#define MEDIA_HOP_PRESSURE 0x4000u // Ретранслятор отстаёт с раздачей.
#define MEDIA_HOP_DEMAND   0x8000u // За последние 3 с был отказ из-за нехватки места.
struct media_lane_hop {
    uint32_t node;          // short31 участника. Для CHECK нужен однозначный адрес в группе.
    uint32_t seconds;       // Секунды Unix.
    uint16_t stamp;         // Миллисекунды 0..999, флаги и свободные слоты.
    uint16_t progress;      // Младшие 10 бит — принято частей этой полосы, остальные — занятость и нагрузка.
    uint16_t held_ms;       // От последнего приёма полосы до передачи в router, монотонные мс с насыщением 65535.
    uint8_t interval;       // Сглаженный интервал между частями. Оба времени в шагах 10 мс плюс 1.
    uint8_t tx_delay;       // Максимальное ожидание отправки на узле. 0 — нет замера, 255 — от 2540 мс.
};

struct media_pkt_block_chunk {
    uint8_t  subcmd;       // MEDIA_SUBCMD_BLOCK_CHUNK
    uint8_t  media_id[16];
    uint8_t  block_id[16];
    uint8_t  transfer_id[16];
    uint32_t chunk;
    uint32_t offset;       // смещение в блоке
    uint16_t data_len;     // 1..MEDIA_BLOCK_DATA_MAX
    uint8_t hops[2];       // Число отметок по каждой из двух возможных полос. В линейном запросе обе 0.
    // После data[data_len] идут сначала hops[0], затем hops[1] записей media_lane_hop.
};

#define MEDIA_BLOCK_CHUNK_HDR_SIZE (sizeof(struct media_pkt_block_chunk))
#define MEDIA_BLOCK_CHUNK_MAX (MEDIA_BLOCK_CHUNK_HDR_SIZE + MEDIA_BLOCK_DATA_MAX + 2*MEDIA_PATH_HOPS*sizeof(struct media_lane_hop))

static inline size_t media_chunk_bytes(const struct media_pkt_block_chunk* ch) {
    return sizeof(*ch) + ch->data_len + (ch->hops[0]+ch->hops[1])*sizeof(struct media_lane_hop);
}

struct media_pkt_block_done {
    uint8_t  subcmd;       // MEDIA_SUBCMD_BLOCK_DONE
    uint8_t  media_id[16];
    uint8_t  block_id[16];
    uint8_t  transfer_id[16];
    uint32_t chunk;
    uint32_t total_size;   // полный размер блока
    uint8_t  status;       // MEDIA_BLOCK_OK, MEDIA_BLOCK_UNAVAILABLE или MEDIA_BLOCK_GAP.
    uint32_t ready[MEDIA_LANES]; // Записанные байты каждой полосы на момент DONE.
};

#define MEDIA_BLOCK_DONE_SIZE (sizeof(struct media_pkt_block_done))

/* Альтернатива для CHECK. parts — известный префикс каждой полосы в частях
 * по 4 КиБ. Ноль — нет сведений о принятых частях, UINT16_MAX — полная копия.
 * В оценку не входит очередь DATA, последнее неполное окончание считается за часть. */
struct media_alternative {
    uint8_t peer[32];             // Ключ Ed25519, действительный только в этой группе.
    uint8_t lanes;                // Возможные полосы, включая ещё пустые выдачи.
    uint16_t parts[MEDIA_LANES];  // Подсказка для сравнения, позицию REQ определяет получатель.
};

/* DONE со статусом READY либо повторное предложение SLOT_READY по UUID недавнего отказа.
 * У SLOT_READY всегда available=1, offer!=0, seed_move=count=0. В конце count рекомендаций.
 * Для полной копии размер полос известен получателю из подписанного описания. */
struct media_pkt_probe_reply {
    struct media_pkt_block_done done;
    uint8_t available;  // Разрешено запросить DATA сейчас, слот не зарезервирован.
    uint8_t complete;   // Локально известна проверенная копия.
    uint32_t seed_move; // Номер предложения автора сменить первого получателя одной полосы, без резерва.
    uint8_t offer;      // Предпочтительные полосы внутри запрошенной маски, без резервирования.
    uint8_t count;      // Число рекомендаций, до MEDIA_QUERY_MAX_HOLDERS.
    struct media_alternative neighbors[]; // После последнего адреса у автора возможен media_plan_leader.
};

/* Выбор автора возвращается в том же ответе, что и предложение первой пары.
 * Версия относится к этому автору и вложению. Ключ проверяется по роли в группе. */
struct media_plan_leader {
    uint8_t peer[32];
    uint64_t version;
};

struct media_plan_key {
    uint8_t media[16], block[16];
    uint32_t chunk, size;
};

/* Самая отстающая выдача блока. Измеряем в частях полосы, включая последнюю
 * короткую. ACK роутера не заменяет позицию записи из отчёта получателя. */
struct media_plan_lag {
    uint8_t child[8];                  // Метка адресата, сопоставляется только внутри дерева.
    uint8_t mask;                      // Одна полоса. Ноль снимает предыдущий сигнал.
    uint16_t ready, acked;             // Позиции поставщика и ACK по этой выдаче.
    uint16_t growth, span_ms, idle_ms; // Прирост отставания за интервал и время без ACK при наличии данных.
};

/* Один снимок на блок. parent — первые восемь байтов ключа только для сопоставления
 * с уже зарегистрированными участниками. Для установки связи нужен полный ключ. */
struct media_plan_status {
    uint8_t subcmd;
    struct media_plan_key key;
    uint64_t session, serial; // Поколение загрузки и номер снимка. Повтор не меняет дерево.
    uint8_t want, repair, root, reserved, connected, active;
    uint8_t free_slots, used, twice, blocked, complete, leave;
    uint8_t parent[MEDIA_LANES][8];
    uint16_t parts[MEDIA_LANES], rate[MEDIA_LANES]; // Записанный префикс и входящая скорость в КиБ/с.
    uint8_t rx_full;                   // Новому поставщику потребуется освободить вход.
    struct media_plan_lag lag;         // Одно наблюдение на весь блок, без потока дополнительных пакетов.
};

struct media_plan_edge {
    // Нулевой адрес в PLAN означает резерв свободных полос у автора
    // из локального описания вложения. Для смены поставщика нужен полный ключ.
    uint8_t peer[32], lanes, repair;
};

struct media_pkt_plan {
    uint8_t subcmd;
    struct media_plan_key key;
    uint64_t session, serial; // Эхо поколения и номер решения координатора.
    uint64_t report;          // Номер исходного PLAN_STATUS. Получатель измеряет возраст по своим часам.
    uint8_t count;            // Ноль — подтверждение регистрации без предложений.
    struct media_plan_edge edges[MEDIA_QUERY_MAX_HOLDERS];
};
#define MEDIA_PLAN_HEADER offsetof(struct media_pkt_plan, edges)

struct media_pkt_cancel {
    uint8_t  subcmd;       // CANCEL, BLOCK_BAD, SEED_HELP или LANE_STORED одной попытки
    uint8_t  media_id[16];
    uint8_t  block_id[16];
    uint8_t  transfer_id[16];
    uint32_t chunk;
    uint8_t lanes; // Для CANCEL 0 снимает весь запрос. Для LANE_STORED ненулевая маска записанных полос.
};

/* Служебный обмен по одной полосе. transfer_id — случайный UUID опроса.
 * ALERT и STATE дополняются историей. QUERY не резервирует слот, но разрешает
 * точный REQ этого UUID от получателя, если координатор выберет эту ветвь. */
struct media_pkt_path_query {
    struct media_pkt_cancel query;
    uint8_t receiver[32];         // Единственный получатель, которому разрешена приоритетная выдача.
};
struct media_pkt_path_state {
    struct media_pkt_cancel query;
    uint8_t count;               // Число отметок с начала доступной истории, включая отправителя.
    struct media_lane_hop hops[];
};

struct media_pkt_path_guide {
    struct media_pkt_cancel query;
    struct media_alternative candidate; // Указанный поставщик уже подтвердил наличие продолжения.
};

/* Перенос A → B на A → C. Номер запроса C → B один и тот же у всех трёх узлов.
 * PREPARE идёт по упорядоченному каналу A → C. READY и COMMIT могут прийти в любом порядке. */
struct media_pkt_seed_link {
    struct media_pkt_cancel request; // UUID будущей выдачи C → B и ровно одна полоса.
    uint8_t previous[16];           // UUID A → B, защищает новую выдачу от запоздалого сообщения.
    uint8_t incoming[16];           // UUID A → C, разрешение действует только на этом входе.
    uint8_t peer[32];               // В PREPARE адрес B, в READY и COMMIT адрес C.
    uint32_t frontier;              // Префикс полосы, уже поставленный автором в очередь для B.
};

/* Первая ветвь A → B → C. B сообщает A ровно те полосы C, которые получает от A.
 * Позиции нужны для выбора адресата. Точное начало передачи задаёт сам C. */
struct media_pkt_seed_child {
    struct media_pkt_cancel parent; // UUID A → B и маска общих полос.
    uint8_t peer[32], id[16];      // Получатель C и UUID B → C.
    uint8_t remove;                // 1 снимает указанные полосы этого UUID.
    uint32_t acked[MEDIA_LANES];   // Последний известный B префикс C с учётом позиции запроса.
};

struct media_pkt_block_overloaded {
    uint8_t  subcmd;       // MEDIA_SUBCMD_BLOCK_OVERLOADED
    uint8_t  media_id[16];
    uint8_t  block_id[16];
    uint8_t  transfer_id[16];
    uint32_t chunk;
    uint32_t retry_after_ms; // рекомендованная задержка перед повтором (ms), 0 = default 2000
};

struct media_pkt_block_relay_full {
    uint8_t  subcmd;       // MEDIA_SUBCMD_BLOCK_RELAY_FULL
    uint8_t  media_id[16];
    uint8_t  block_id[16];
    uint8_t  transfer_id[16];
    uint32_t chunk;
    uint8_t released;     // SOURCES освобождает эти полосы текущего UUID. Остальные продолжаются.
    uint16_t num_relay_nodes; // 0..5, ноль допустим при released.
    struct media_alternative neighbors[];
};

#define MEDIA_RELAY_FULL_HDR_SIZE (sizeof(struct media_pkt_block_relay_full))

#pragma pack(pop)

#ifdef __cplusplus
}
#endif
#endif
