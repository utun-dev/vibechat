/* media_delivery — поиск держателей и доставка блоков файлов CHAT-канала, включая промежуточную раздачу (relay).
 * После регистрации файла через media_index автор вызывает announce_media; получатель загружает его через media_download.
 * Суперузлы обмениваются сведениями о наличии блоков; держатели выдают подписанные блоки, загрузчик собирает файл.
 * Чат-сервис вызывает init и затем destroy; bind — другое имя init, вызывать оба последовательно нельзя.
 * Сеть работает в uasync. Запись диапазонов, проверку и сборку выполняет media_async.
 * У каждой выдачи свой offset/UUID/waiter. DONE завершает запрошенный диапазон.
 * Один слот объединяет все полосы блока для одного узла. Для DM используется dm_media/file_transfer. */
#ifndef MEDIA_DELIVERY_H
#define MEDIA_DELIVERY_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include "../lib/ll_queue.h"
#include "../lib/sqlite3.h"
#include "../lib/file_io.h"
#include "media_delivery_proto.h"

struct UTUN_INSTANCE;
struct TOPO_GROUP;
struct md_sql_job;

/* Общая отправка медиа из delivery/download: копирует payload, проверяет допуск, подписывает и шифрует.
 * force разрешает превышение порога send_q; 0 — принято, -1 — ошибка. Только uasync. */
int md_send_key(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], const uint8_t* data, size_t len, int force);

/* Подписать каноническое объявление holder для group. row — wire LE, id в подпись не входит.
 * private_key — Ed25519 seed держателя; 0/-1. Caller хранит неизменные поля и подпись вместе. */
int media_delivery_sign_holder(const uint8_t group_ed[32], struct media_pkt_sync_entry* row, const uint8_t private_key[32]);

/* Создать/переиспользовать своё подписанное объявление PROCESSING и отправить S; только uasync. */
void media_delivery_send_processing(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
    const uint8_t media[16], const uint8_t block[16], uint32_t chunk);

// ── константы ──

#define MEDIA_REPL_TIMEOUT_TB      20000       // начальный таймаут 2s (0.1ms)
#define MEDIA_REPL_TIMEOUT_MAX_TB  300000      // предел повторов 30s
#define MEDIA_REPL_POLL_TB         300000      // периодическая сверка 30s, включая потерю CHANGED
#define MEDIA_REPL_WATCHDOG_TB     2000        // контроль дедлайна/очереди/CM каждые 200ms
#define MEDIA_QUERY_TIMEOUT_TB     20000       // таймаут QUERY 2s
#define MEDIA_DISCOVERY_TIMEOUT_TB 20000       // окно откликов на групповую рассылку 2s
#define MEDIA_HAVE_BLOCK_TIMEOUT_TB 20000      // объявлен 2s; текущий HAVE_BLOCK не ждёт ACK и не ставит этот таймер
#define MEDIA_DL_STALL_TIMEOUT_TB  20000       // Мягкий порог поиска альтернатив, 2с в единицах 0.1мс.
#define MEDIA_RESERVE_TTL_TB       60000       // Слот ждёт BLOCK_REQ и готовность обеих сторон до 6 с.
#define MEDIA_DL_NETWORK_WAIT_TB   300000      // Сетевое ожидание без новых байтов, до 30с.
#define MEDIA_AUTO_SMALL_BYTES     (2 * 1024 * 1024) // Размер первой очереди фоновой докачки в байтах.
#define MEDIA_IO_BATCH_BYTES       (32 * 1024) // Чтение TX и объединение соседних записей в очереди RX.
#define MEDIA_DL_MAX_ATTEMPTS      3           // последовательных сбоев держателя без прогресса
#define MEDIA_INDEXED_TX_SLOTS     6           // начальный лимит выдач для всех источников
#define MEDIA_SLOT_WAITERS         64          // максимум пиров, ожидающих подсказку
#define MEDIA_SLOT_HINT_TB         20000       // До 2 с на повторное предложение полос после отказа.

// ── структуры ──

struct media_super_peer {
    uint64_t group_id;          // CHAT-группа и следующий Ed25519 образуют ключ очереди.
    uint8_t peer_ed[32];        // Полный адрес суперузла, включая курсор репликации.
    struct media_pkt_sync_req request;  // Неизменяемый запрос до успешного commit/отмены.
    struct media_pkt_sync_req response; // Один ожидающий выдачи запрос пира; ответы вычисляются из БД.
    struct md_sql_job *request_sql, *page_sql, *merge_sql; // Слабые READ/WRITE; remove отсоединяет до free peer.
    uint8_t* response_page;     // Готовый worker snapshot до успешного send либо нового запроса/отмены.
    size_t response_size;
    uint64_t deadline_tb;       // Дедлайн запроса, idle-сверки или повторного открытия CM.
    uint32_t timeout_tb;        // Задержка повторов 2..30s, сбрасывается после commit.
    uint8_t connected;          // Рабочий путь по событию CM, включая непрямой.
    uint8_t request_pending, request_send, response_pending;
    uint8_t dirty;              // CHANGED во время запроса: после commit проверить ещё раз.
    uint8_t changed;            // Наш CHANGED ожидает места в router send_q.
    void* timeout_timer;       // Watchdog восстанавливает и потерянный waiter при reset router.
    void* pump;                // Отменяемая отложенная отправка; waiter не вызывает её рекурсивно.
    struct queue_waiter_handle waiter;
    struct CONN_MGR_HANDLE* connection; // собственное CM-владение; восстановлением пути управляет CM
    struct media_delivery_ctx* md; // обратная ссылка
};

// per-file download tracking (source node admission control)

struct md_file_load {
    struct ll_entry ll;          // индекс по media_id (16 байт)
    uint8_t  media_id[16];
    int      active_downloads;   // текущее число исходящих стримов
    uint8_t downloader_keys[15][32]; // Ed25519 запросившего каждый исходящий поток.
};

/* Каталог уникален по (group,block,holder). Только подписанные строки; максимум (status,version), затем каноническое тело.
 * Только реальное изменение получает новый AUTOINCREMENT ID; повторы не меняют sqlite_sequence.
 * ID источника не становится локальным ID. Страница и RX-курсор сохраняются атомарно.
 * Верхняя граница выдачи — sqlite_sequence, включая удалённые ID и промежутки других групп. */

struct media_served_node {
    uint64_t group_id;          // CHAT-группа регистрации и следующий Ed25519 образуют ключ.
    uint8_t peer_ed[32];        // Полный адрес зарегистрированного участника.
    int64_t  joined_at;         // timestamp регистрации
};
/* Число выбранных полос в битовой маске. */
static inline unsigned md_lane_count(unsigned mask) {
    unsigned n = 0;
    for (; mask; mask &= mask-1) n++;
    return n;
}

/* Карта докачки и ретрансляции. Внутри полос нет дыр. */
struct md_piece_map {
    uint32_t bytes[MEDIA_LANES]; // Длина префикса полосы в байтах без пропусков.
};

/* Число байтов полосы i в префиксе файла длиной size, включая короткий хвост. */
static inline uint32_t md_lane_size(uint32_t size, unsigned i) {
    uint32_t tail = size % MEDIA_STRIDE, start = i * MEDIA_PIECE_BYTES;
    uint32_t n = tail > start ? tail - start : 0;
    return size / MEDIA_STRIDE * MEDIA_PIECE_BYTES + (n < MEDIA_PIECE_BYTES ? n : MEDIA_PIECE_BYTES);
}

/* Учитываем [begin,end) только в непрерывном покрытии подтверждённых DATA.
 * Повторы не прибавляют объём. После разрыва пропуски не считаем полученными. */
static inline void md_ack_range(struct md_piece_map* map, uint32_t begin, uint32_t end) {
    while (begin < end) {
        unsigned i = begin/MEDIA_PIECE_BYTES % MEDIA_LANES;
        uint32_t limit = (begin/MEDIA_PIECE_BYTES+1)*MEDIA_PIECE_BYTES;
        if (limit > end) limit = end;
        uint32_t from = md_lane_size(begin,i), to = from+limit-begin;
        if (from <= map->bytes[i] && to > map->bytes[i]) map->bytes[i] = to;
        begin = limit;
    }
}

/* Порог первой раздачи по всем блокам файла. Ровно 90% ещё недостаточно. */
static inline int md_seed_ready(uint64_t delivered, uint64_t size) {
    return size && delivered*10 > size*9;
}

/* Физическое смещение следующего байта полосы i после bytes принятых байтов. */
static inline uint32_t md_lane_offset(unsigned i, uint32_t bytes) {
    return bytes / MEDIA_PIECE_BYTES * MEDIA_STRIDE + i * MEDIA_PIECE_BYTES + bytes % MEDIA_PIECE_BYTES;
}

/* Длина сплошного префикса файла ограничена первой недокачанной полосой. */
static inline uint32_t md_prefix(const struct md_piece_map* map, uint32_t size) {
    uint32_t end = size;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        uint32_t pos = md_lane_offset(i, map->bytes[i]);
        if (pos < end) end = pos;
    }
    return end;
}

/* Цепочка последней принятой части полосы, даже при отдаче более старой части.
 * Последняя отметка принадлежит нам. Перед отправкой дополняем её копию. */
struct md_lane_path {
    uint64_t received_tb; // Монотонная отметка получения в единицах 0,1 мс.
    uint8_t count;        // 1..MEDIA_PATH_HOPS, включая местный узел.
    struct media_lane_hop hops[MEDIA_PATH_HOPS];
};

/* Перевести миллисекунды в компактный интервал, оставляя ноль для отсутствующего замера. */
static inline uint8_t md_time_sample(uint64_t ms) {
    return ms >= 2540 ? 255 : 1+ms/10;
}

/* Создать локальную отметку при получении или чтении с диска. */
struct media_lane_hop md_local_hop(struct UTUN_INSTANCE* inst, int origin);

/* Взять моментальный срез полосы активного источника. dst вмещает MEDIA_PATH_HOPS отметок.
 * now — текущее время tb. Возвращает число заполненных отметок, включая себя. */
struct media_block_source;
unsigned md_lane_snapshot(const struct media_block_source* src, unsigned lane, struct media_lane_hop* dst, uint64_t now);

/* Загрузка и каждая выдача удерживают источник отдельной ссылкой.
 * available — записанный префикс. Прочие диапазоны доступны через map. */
struct media_block_source {
    uint64_t group_id;
    uint8_t  media_id[16];
    uint8_t  block_id[16];          // group_id, media_id и block_id образуют ключ индекса.
    uint32_t chunk;
    uint32_t size;
    uint32_t available;
    struct md_piece_map map;         // Непрерывные участки за пределами available.
    struct md_lane_path paths[MEDIA_LANES]; // Только актуальная цепочка каждой полосы, не сохраняется на диск.
    uint64_t author_size;           // Полный размер своего вложения. У держателя чужой копии 0.
    struct md_piece_map sampled;    // Позиции на начало измерения потребности исходящих выдач.
    uint64_t measured_us, recover_tb; // Начало измерения и срок повторного подключения снятых полос.
    uint32_t backlog;                // Готовые, ещё не отправленные байты всех ветвей.
    uint8_t pressure, suspended;      // Устойчивый дефицит отдачи и временно снятые входящие полосы.
    uint64_t base;                   // Начало блока в индексированном файле; для temp — 0.
    unsigned refs;
    uint8_t indexed, owned, verified, failed;
    uint8_t persistent;              // Растущий источник использует файл кеша.
    uint8_t retire;                  // Готовый файл зарегистрирован, последняя выдача может убрать кеш.
    struct ll_entry* entry;
    struct media_delivery_ctx* md;
    struct file_io_temp storage;     // Путь temp либо индексированного файла; открытых FILE не хранит.
};

struct stream_ctx;
struct media_destination;
struct md_sql_job;
struct media_slot_waiter {
    uint8_t peer[32];               // Один адресат в группе, дубликаты обновляют запрос на том же месте.
    struct media_pkt_block_req req; // Последняя маска, позиции и UUID. Без файла, ссылки на источник и резерва.
    uint64_t group, deadline;       // Авторизованная группа для отправки и срок жизни в tb.
};
#define MEDIA_RECENT_TRANSFERS 256
/* Ограниченная история отдач: только их получатель может попросить перепроверку. */
struct media_sent_block {
    uint64_t group, generation, deadline;
    uint8_t peer[32], media_id[16], block_id[16], transfer_id[16];
    uint32_t chunk;
    uint8_t cached;
};
/* Измерение пропускной способности без остановки router. Время в мкс BOOTTIME. */
struct md_tx_control {
    void* timer;                    // Единственный таймер для непустого списка выдач.
    uint64_t sampled, next_probe, next_growth, demand_until; // Последний срез, сроки пробы, роста и действия спроса.
    uint64_t delay, base_time, candidate, others; // Задержка и объёмы DATA до паузы.
    uint8_t queue_sample;        // Последний максимум времени ожидания отправки для media_lane_hop.
    unsigned used_slots, limit, rising, high, quiet;   // Занятость и последовательные интервалы.
    unsigned period_ms, percent, mode;           // 0 — проба, 1 — фиксированный, 2 — без проверки.
    uint32_t serial;                // Локальные номера выдач и предложений переноса. Ноль не используется.
    int changed, probing;           // Состав менялся, одна выдача приостановлена.
};

struct media_delivery_ctx {
    struct md_tree* trees;       // Оперативные деревья суперузла. Детали не попадают в SQLite.
    void* tree_pump;             // Общая отложенная обработка снимков за проход uasync.
    int planner;                 // UTUN_MEDIA_PLANNER=1 включает координацию. Без неё поиск автономный.
    struct media_slot_waiter future[16]; // Ожидают подтверждения входа, не занимают слоты.
    uint64_t next_manual;       /* Порядок ручных запросов до асинхронного чтения файла. */
    struct md_reservation* reservations; // Согласованные слоты до первого BLOCK_REQ и UP.
    unsigned retired_next;
    struct { uint64_t group, until; uint8_t peer[32], id[16]; } retired[64]; // Ограниченная память отмен и завершённых UUID.
    struct stream_ctx* streams;
    struct media_destination* destinations; // Активные писатели нормализованных путей, входящие и исходящие.
    struct md_sql_job* sql_jobs; // Uasync-владение принятыми SQL; quiesce отсоединяет поздние callbacks.
    unsigned slot_waiter_count;
    struct media_slot_waiter slot_waiters[MEDIA_SLOT_WAITERS];
    struct md_directory* directory; // Снимки участников, только в пределах поколения группы.
    uint8_t path_coordination; // Стенд. 0 — локальный поиск, 1 — помощь суперузла, 2 — помощь автора.
    struct md_tx_control tx;        // Регулятор числа выдач по подтверждённым DATA.
    struct md_swarm* swarms;        // Курсоры рекомендаций и наличие полной копии по блокам.
    int trace_routes; // Стенд связывает UUID служебного запроса с прохождением коротких пакетов по маршруту.
    unsigned search_width, suggestions; // Параллельные пробы на файл и размер ответа.
    uint64_t search_refill;         // Последнее пополнение общего бюджета проб, 0.1 мс.
    unsigned search_tokens;         // Бюджет исходящих проверок данного экземпляра.
    unsigned recent_next;
    struct media_sent_block recent[MEDIA_RECENT_TRANSFERS];
    int      initialized;
    uint8_t  is_supernode;         // Диагностическое «есть хотя бы одна группа с нашей ролью supernode».
    uint8_t  source_epoch[16];     // Сохранённое поколение каталога; перезапуск сервиса его не меняет.
    void*    reconcile_timer;      // Периодическое перечитывание ролей и восстановление CM после ошибок.
    uint8_t  active_streams;       // Выдачи индексированных файлов; растущий relay ограничен отдельно на блок.
    uint8_t  stream_completed;     // 1 = хотя бы один стрим завершился (для тестов)
    uint8_t  streams_started;      // Диагностический счётчик запусков, по модулю 256.
    int      dl_stall_timeout_tb;  // таймаут простоя загрузки (по умолч. MEDIA_DL_STALL_TIMEOUT_TB)
    int      query_timeout_tb;     // Дедлайн одной попытки QUERY, независимо от входящих чанков; 0 — 2с.
    int      dl_max_attempts;      // отказов держателя подряд (по умолч. MEDIA_DL_MAX_ATTEMPTS)
    sqlite3* db;                   // = inst->topo_sqlite_db (кешируем для удобства)
    struct ll_queue* served_nodes;  // media_served_node, индекс (group_id, Ed25519); регистрации независимы по группам
    struct ll_queue* super_peers;   // media_super_peer — только суперузел
    struct ll_queue* downloads;     // media_download — активные загрузки
    struct ll_queue* block_sources; // media_block_source, заимствованный индекс по block_id.
    struct ll_queue* file_loads;   // md_file_load — per-file download count (source node)
    struct UTUN_INSTANCE* inst;
};

/* Выдача по плану. Сформировать снимок исходящих слотов для одного блока.
 * После подтверждения входа проверить ранние запросы к этому блоку. */
void md_plan_capacity(struct media_delivery_ctx* md, uint64_t group, struct media_plan_status* status);
void md_plan_resume(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16], uint32_t chunk);
/* На авторе выбрать доступный суперузел для media в группе group. При успехе
 * вернуть 1 и записать его ключ в peer. До первой выдачи это предварительный выбор. */
int md_plan_candidate(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16], uint8_t peer[32]);
/* Вернуть 1, пока узел ведёт дерево хотя бы одного блока этого вложения. */
int md_plan_managing(struct media_delivery_ctx* md, uint64_t group, const uint8_t media[16]);
/* Отправить снимок удалённому координатору. Координатор сам в дереве не участвует. */
int md_plan_publish(struct media_delivery_ctx* md, uint64_t group, const uint8_t leader[32], const struct media_plan_status* status);

// ── Жизненный цикл и роль узла ──

// Создать таблицы/контекст и подключить router и подписки; 0/-1. Общие БД, media_index и chat_core уже готовы.
int  media_delivery_init(struct UTUN_INSTANCE* inst);

/* Worker внутри общей WRITE: проверить/создать каталог, вернуть persisted epoch[16].
 * Не открывает транзакцию и не обращается к runtime. SQLITE_OK/положительный SQLite code. */
int media_delivery_prepare_write(sqlite3* db, uint8_t epoch[16]);

/* Uasync после успешного commit prepare: создать runtime без SQL, epoch копируется. 0/-1.
 * media_async, topology, media_index и chat_core уже готовы; callbacks не вызываются до активации. */
int media_delivery_activate(struct UTUN_INSTANCE* inst, const uint8_t epoch[16]);

/* Uasync до media drain: отменить producers и отсоединить SQL; destroy завершает освобождение runtime. */
void media_delivery_quiesce(struct UTUN_INSTANCE* inst);

// Отменить загрузки/выдачи/репликацию и снять подписки; workers исходящих писателей уже завершены, группы/БД ещё живы.
void media_delivery_destroy(struct UTUN_INSTANCE* inst);

// Вызывает init целиком; использовать вместо init, а не как следующий этап. 0/-1.
int  media_delivery_bind(struct UTUN_INSTANCE* inst);

/* Регистрирует поиск копии в CHAT-группе на весь её срок жизни; 0/-1, только uasync. */
int media_delivery_group_init(struct TOPO_GROUP* group);

/* Поиск полных копий count файлов items в группе одним подписанным broadcast с UUID request_id. Копирует данные, 0/-1. */
int media_delivery_discover(struct TOPO_GROUP* group, const uint8_t request_id[16],
    const struct media_discovery_item* items, unsigned count);

// Перечитать актуальные роли из peers_* и согласовать владение CM по каждой CHAT-группе; только uasync.
// Обычно вызывается автоматически по member_sync и периодически; не изменяет подписанные роли в БД.
void media_delivery_refresh_roles(struct UTUN_INSTANCE* inst);

// ── Внутренний учёт выдач ──

// Внутреннее завершение исходящей выдачи: снять единицу active_streams и отметить завершение для диагностики.
void media_delivery_stream_done(struct UTUN_INSTANCE* inst);

// ── Анонсы доступности блоков ──

/* Автор анонсирует свои блоки суперузлам CHAT-группы (HAVE_BLOCK), чтобы первый
 * скачивающий мог найти держателя через QUERY. Вызывается после регистрации медиа.
 * Собственные зарегистрированные блоки добавляются в локальный каталог и без удалённых суперузлов. */
void media_delivery_announce_media(struct UTUN_INSTANCE* inst, uint64_t group_id,
                                   const uint8_t* media_id, const uint8_t* block_ids,
                                   int num_blocks);

/* Отправить один HAVE_BLOCK суперузлу через подписанный/зашифрованный router. Общий helper
 * для announce_media / announce_local_blocks / media_download. */
void media_delivery_send_have_block(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t peer[32],
                                    const uint8_t* media_id, const uint8_t* block_id, uint32_t chunk);

/* Переанонсировать суперузлам ВСЕ локальные блоки (media_files по ключу держателя).
 * Вызывается при старте после синхронизации, чтобы суперузел восстановил свой
 * block_availability для уже скачанных ранее медиа. Идемпотентно на суперузле.
 * Некорректные SQL-типы/длины UUID, chunk вне uint32 и неканонический ID канала пропускаются с WARN.
 * Ошибка SQL завершает обход с ERROR; уже отправленные корректные анонсы сохраняются.
 * Анонсы best-effort, void не подтверждает доставку; UUID копируются до вложенных SQL/отправок. */
void media_delivery_announce_local_blocks(struct UTUN_INSTANCE* inst);

// ── Отмена работы канала ──

/* Отменить всё активное, что связано с каналом (локальное удаление канала):
 * загрузки с group_id, их relay-контексты и super_peers этой группы.
 * Каталог группы и её RX-курсоры удаляются одной транзакцией; ошибка очистки логируется. */
void media_delivery_cancel_channel(struct UTUN_INSTANCE* inst, uint64_t group_id);

/* Зарезервировать путь в общей базе перед любой подготовкой файла; NULL — занят/ошибка.
 * Владелец освобождает handle после завершения всех записей, включая ошибку/отмену. Только uasync. */
struct media_destination* media_delivery_reserve(struct UTUN_INSTANCE* inst, const char* path);

/* Uasync без SQL: та же эксклюзивная reservation по нормализованному path, root уже снят worker.
 * base — frozen media_base этой БД; path внутри него. NULL=занят/OOM/неверный путь/сервис остановлен.
 * До release другой writer того же пути не стартует; для async cleanup держать до фиксации удаления индекса. */
struct media_destination* media_delivery_reserve_base(struct UTUN_INSTANCE* inst, const char* path, const char* base);

/* Uasync, ровно один release на принятый handle; NULL допустим.
 * Destroy отсоединяет reservation, не освобождая handle: поздний SQL callback после stop/restart безопасно завершает release.
 * Caller больше не пишет файл после destroy media_delivery; инстанс обычно жив до общего DB drain. */
void media_delivery_release(struct UTUN_INSTANCE* inst, struct media_destination* destination);

/* Uasync: путь зарезервирован для записи или удерживается активной выдачей. */
int media_delivery_path_busy(struct UTUN_INSTANCE* inst, const char* path);

/* Только активные выдачи, без учёта резерваций загрузчика. */
int media_delivery_path_serving(struct UTUN_INSTANCE* inst, const char* path);

/* Создать уникальный temp блока с одной producer-ссылкой; NULL — ошибка.
 * publish будит выдачи после записи/проверки: 0 <= available <= size, verified разрешён только для полного проверенного блока.
 * abort отсоединяет индекс и будит выдачи для отправки ошибки; недоступный получатель освобождается по таймауту.
 * release снимает ссылку; проверенный temp живёт до завершения последней выдачи. Только uasync. */
struct media_block_source* md_block_create(struct media_delivery_ctx* md, uint64_t group_id,
    const uint8_t media_id[16], const uint8_t block_id[16], uint32_t chunk, uint32_t size, const char* destination, int persistent);

void md_block_publish(struct media_block_source* source, uint32_t available, int verified);
/* Вход от автора появился после выдач этого блока. Объявить ему уже открытые выдачи общих полос. */
void md_seed_existing(struct media_block_source* source, unsigned mask);
void md_block_abort(struct media_block_source* source);

/* Переключить новые запросы на зарегистрированный файл, не обрывая текущие выдачи. */
void md_block_retire(struct media_block_source* source);
void md_block_release(struct media_block_source* source);

/* Чтение доступных держателей одного блока в SQL-снимке, для локального поиска и ответа QUERY. */
int md_query_holders_read(sqlite3* db, const uint8_t self[32], const char* channel, const uint8_t requester[32],
    const uint8_t media_id[16], struct media_pkt_query_resp_entry* result);

// ── Внутренний учёт нагрузки на файл ──
struct md_file_load* md_file_load_find(struct media_delivery_ctx* md, const uint8_t* media_id);

int  md_file_load_inc(struct media_delivery_ctx* md, const uint8_t* media_id, const uint8_t peer[32]);

void md_file_load_dec(struct media_delivery_ctx* md, const uint8_t* media_id, const uint8_t peer[32]);

#ifdef __cplusplus
}
#endif
#endif
