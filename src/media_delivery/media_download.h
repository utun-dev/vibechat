/* media_download — загрузка канального файла по media_index_result: QUERY держателей → блоки → проверка/сборка.
 * Состояние хранит inst->md. Для DATA обе стороны обязаны подтвердить готовность через conn_mgr (см. conn_mgr.h).
 * Старт копирует метаданные result; callbacks и сетевой автомат выполняются в uasync, проверка и сборка — в media_async.
 * FILE/RW: перед сетью worker фиксирует preparation, после durable файла — индекс. SQL не использует legacy.
 * В SQL-фазе dl удерживается ссылкой до callback; cancel снимает active, поздний результат не возобновляет загрузку.
 * QUERY: одна пачка до 32 блоков в полёте, отдельный UUID/дедлайн, источники только своей группы и автор.
 * Без суперузлов: автор по живому BGP-пути и пакетный поиск копий по группе при необходимости.
 * До четырёх кандидатов в ответе QUERY; от 1 до 16 одновременно используемых узлов, слоты переиспользуются.
 * Кандидаты копятся из локального каталога и сети; OVERLOADED откладывает конкретного держателя.
 * У каждой попытки свой UUID. Кеш хранит префикс или разреженный блок с картой записанных участков.
 * Relay читает только записанные байты. После заполнения всех участков проверяем подпись целого блока.
 * Проверенный temp независимо удерживают relay-выдачи. Итоговый файл публикуется после полного SHA-256.
 * done сообщает результат, а не гарантирует доставку другим участникам. */
#ifndef MEDIA_DOWNLOAD_H
#define MEDIA_DOWNLOAD_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "../lib/ll_queue.h"
#include "media_delivery.h"

struct UTUN_INSTANCE;
struct TOPO_GROUP;
struct media_index_result;
struct CONN_MGR_HANDLE;
struct media_block_source;
struct media_destination;

/* максимальное число узлов-держателей одного блока (кандидатов на фейловер) */
#define MD_MAX_HOLDERS_PER_BLOCK 64
#define MD_REGULAR_PEERS 16 // Верхняя граница настройки числа поставщиков файла.
#define MD_MAX_PEERS (MD_REGULAR_PEERS+1) // Резерв для приоритетного переноса.
#define MD_SEARCH_MAX 6 // Только служебные проверки, независимо от слотов DATA.

enum md_wait_reason { MD_WAIT_NONE, MD_WAIT_SEARCH, MD_WAIT_SLOT, MD_WAIT_RETRY };
enum md_discovery_state { MD_DISCOVERY_DISABLED, MD_DISCOVERY_AUTHOR, MD_DISCOVERY_QUEUED, MD_DISCOVERY_WAIT, MD_DISCOVERY_CLOSED };

/* ── состояние блока в конечном автомате загрузки ── */
enum md_block_state {
    MD_BLK_IDLE = 0,   /* ещё не запрошен */
    MD_BLK_CONN,       /* conn_mgr_open в процессе, BLOCK_REQ ещё не отправлен */
    MD_BLK_REQ,        /* BLOCK_REQ отправлен, ждём первый чанк */
    MD_BLK_RECV,       /* чанки идут */
    MD_BLK_WAIT,       /* Причина в wait_reason: поиск, занятые слоты или retry_at_tb. */
    MD_BLK_VERIFY,     /* Сеть больше не владеет слотом; фоновая проверка полного файла. */
    MD_BLK_DONE,       /* Полный локальный блок с валидной подписью. */
    MD_BLK_FAILED      /* попытки исчерпаны */
};

/* ── состояние одного блока ── */
struct md_pull {
    uint8_t slot[16]; // UUID подтверждённого слота поставщика.
    uint8_t reserving, connecting; // Ожидается GRANTED или локальный UP для первого BLOCK_REQ.
    uint8_t previous, moving; // Индекс прежнего поставщика + 1 и ещё не подхваченные полосы.
    uint8_t planned; // Разрешён резерв до записи первой части у назначенного поставщика.
    uint8_t priority; // Подтверждённое назначение автора или координатора.
    uint8_t continuation; // Сам получаю продолжение от нового адресата автора.
    struct media_pkt_seed_link link; // На новом входе от автора — кому предложить продолжение после записи.
    uint64_t link_until; // Однократный приоритет до этого момента в 0,1 мс. Слот не занят.
    uint8_t retried; // Допускается один повтор исходного RESERVE.
    struct media_pkt_block_req reserve; // Неизменные параметры повтора, даже если текущая позиция ушла вперёд.
    uint8_t id[16], lanes; // UUID и маска полос, закреплённых за поставщиком.
    uint8_t periodic; // Фоновая проверка разрешает сравнение DATA при наличии слота.
    uint8_t stalled; // CHECK только остановившейся полосы, включая продолжение по рекомендациям.
    uint8_t invited; // Прямое приглашение автора. Пробуем при первом свободном CHECK этого файла.
    uint32_t seed_move; // Номер предложения автора, которое принимаем точным REQ.
    uint8_t exact; // При переносе / сравнении поставщик должен принять всю маску или отказать.
    uint8_t checking; // Служебная проверка не владеет полосами.
    uint64_t visited; // Уже опрошенные узлы этой цепочки перенаправлений.
    uint32_t pos; // Полезные байты, принятые по этому запросу.
    uint64_t last[MEDIA_LANES]; // Последний прогресс каждой полосы, в 0.1 мс.
    uint32_t interval[MEDIA_LANES]; // Сглаженный интервал DATA каждой полосы, 0.1 мс, ноль до второй части.
    int holder, block; // Индексы в таблицах файла.
    uint64_t started, progress; // Монотонные отметки в 0.1 мс, ноль — окно свободно.
};

/* Временная вторая выдача одной полосы. Оба окна принадлежат файлу.
 * Перед освобождением любого окна сравнение снимается. */
struct md_comparison {
    struct md_pull *current, *trial; // NULL вне сравнения.
    unsigned lane;                   // Одна полоса 0..7.
    uint64_t start, deadline;         // Время первого DATA кандидата и конец замера, 0.1 мс.
    uint32_t cursor[2], base[2];      // Позиции текущего и кандидата сейчас и в начале замера.
};

/* Снимок ответа кандидата. Перед переносом сверяем его с текущей позицией получателя. */
struct md_candidate {
    uint8_t hinted;            // Вероятные полосы по совету соседа или встречному запросу. Не даёт права запускать DATA.
    uint16_t hint_parts[MEDIA_LANES]; // Подсказки о прогрессе. Устаревают вместе с hinted.
    uint64_t hint_until;       // Срок подсказки, 0,1 мс. Отдельно от карты проверенных позиций.
    uint64_t cm_visited;         // Посещённые узлы фоновой пробы на время подключения.
    uint8_t cm_periodic;         // После UP повторно оценить пробу с DATA.
    uint64_t useful_tb;          // Последний принятый новый DATA, в единицах 0,1 мс. Ноль до первого DATA.
    uint64_t until;              // Срок актуальности карты READY/DONE, 0.1 мс.
    uint32_t first_tb;           // Время до первого полезного DATA последнего окна, 0.1 мс.
    uint64_t rivals;            // Биты разных соперников, после сравнения с которыми оставили этого поставщика.
    uint64_t last_probe;         // Последняя служебная проба, 0.1 мс. Сначала сравниваем давно не проверявшихся.
    uint64_t probe_retry;        // Повтор служебной пробы после тайм-аута или ошибки, 0.1 мс.
    uint64_t request_epoch;      // Эпоха канала последнего BLOCK_REQ, ноль после выхода из очереди.
    uint32_t request_end;        // Следующий номер после запроса, сравнивается с tx_sent по модулю 2^32.
    uint8_t deferred;            // Повтор уже отложен и отражён в журнале.
    uint8_t slot_id[16], slot_lanes; // Только последний отказ на CHECK или REQ. Новый запрос отменяет ожидание.
    uint64_t slot_until;         // До какого момента принимаем адресный SLOT_READY, в 0,1 мс.
    uint32_t ready[MEDIA_LANES]; // Позиции доступных полос при наличии места у поставщика.
    uint32_t seed_move;         // Номер переноса из последнего READY автора, живёт до until.
    uint8_t offer;               // Разрешённая маска READY, включая полосы того же растущего окна.
    uint8_t depth;               // Число рекомендаций от начального источника.
};

struct media_download_block {
    struct media_plan_status reported;  // Последняя версия отчёта координатору.
    struct media_pkt_plan offers;       // Решение до проверки доступности слотов загрузки.
    uint64_t plan_sent, plan_reply, plan_sample; // Отправка, время создания подтверждённого снимка и замер, в 0,1 мс.
    uint64_t plan_until[MEDIA_QUERY_MAX_HOLDERS]; // Срок каждого совета, новые пакеты не продлевают старые.
    uint8_t plan_wait;                  // Маска советов, ожидающих первого DATA уже согласуемой пары.
    uint32_t sample_pos[MEDIA_LANES];   // Приём в начале секундного интервала.
    uint16_t plan_rate[MEDIA_LANES];    // Последняя скорость в КиБ/с.
    struct md_candidate candidates[MD_MAX_HOLDERS_PER_BLOCK]; // Параллельно holders.
    uint64_t free_since;        // Начало поиска текущего набора свободных полос, 0,1 мс.
    uint8_t unassigned;         // Маска, к которой относится free_since.
    uint8_t released;           // Полосы, снятые автором при переносе, до следующего полезного DATA.
    uint8_t closed_seed[16], closed_lanes; // Последний закрытый вход автора, если READY ещё в пути.
    uint64_t closed_until;      // До этой отметки 0,1 мс можно подхватить ещё свободную полосу этого UUID.
    uint8_t search_limited;     // Пока действует search_at, обход касался только действующих поставщиков.
    uint64_t checked;            // Уже опрошенные в текущем обходе кандидаты.
    uint64_t search_at;          // Следующий обход при отсутствии новых адресов.
    uint64_t repair_at;          // Когда снова можно проверить зависшую полосу параллельно поиску свободных.
    unsigned search_step;        // Ступень задержки между безрезультатными обходами.
    uint8_t  block_id[16];
    uint8_t  transfer_id[16];    /* Текущая попытка, меняется до отправки BLOCK_REQ. */
    struct media_block_source* source; // Producer-ссылка для relay, не владеет долговременным файлом.
    struct media_destination* cache_hold;     /* Не даёт cleanup удалить блок под записью/чтением. */
    char cache_path[1024];                    /* Пустой только у внутренних временных fixtures. */
    uint8_t holders[MD_MAX_HOLDERS_PER_BLOCK][32];  /* Ed25519 держателей блока. */
    int      num_holders;
    int      holder_idx;        /* текущий держатель (-1 = нет) */
    uint64_t failed_holders;    /* Кандидаты, уже исчерпанные этой загрузкой. */
    uint64_t holder_retry[MD_MAX_HOLDERS_PER_BLOCK]; /* Повтор после перегрузки или сетевого сбоя держателя. */
    uint8_t  timeouts[MD_MAX_HOLDERS_PER_BLOCK]; /* Последовательные отказы держателя без новых данных. */
    uint8_t  holder_busy[MD_MAX_HOLDERS_PER_BLOCK]; /* Насыщаемая ступень задержки; перегрузка не расходует attempts. */
    int      attempts;          /* 0..max (фейловеры/провалы блока) */
    uint32_t bytes_received;    /* Сумма записанных байтов, включая непоследовательные диапазоны. */
    struct md_piece_map received; // Включает принятые данные, ожидающие файлового worker.
    struct md_pull primary; // Окно основного держателя.
    uint32_t rates[MD_MAX_HOLDERS_PER_BLOCK]; // Сглаженная скорость полезных байтов/с.
    uint8_t contributors[MD_MAX_HOLDERS_PER_BLOCK][16]; // Последняя принятая попытка каждого источника.
    uint64_t waiting_until; // Нет источника, повторить поиск по таймеру или событию.
    unsigned wait_step, writes, probes, sequence; // Ступень повтора, очередь записи, бюджет проб, поколение карты.
    uint32_t request_offset;    /* Неизменное смещение в текущем BLOCK_REQ. */
    uint32_t expected_size;     /* реальный размер блока (последний короче) */
#ifdef UTUN_CHAT_PROFILE
    uint64_t sample_us, received_us; /* Последняя сводка и время приёма предыдущего чанка. */
    uint64_t write_us, max_write_us, max_gap_us; /* Затраты записи и максимум паузы за интервал. */
    unsigned chunk_count, write_count; /* Отдельно число принятых пакетов и записей на диск. */
#endif
    uint8_t  state;             /* enum md_block_state */
    uint64_t network_wait_tb;   /* Сумма сетевых пауз с последнего прогресса без ожидания локальных слотов. */
    uint64_t last_progress_tb;  /* get_time_tb() последнего чанка/прогресса */
    uint64_t retry_at_tb;       /* Не запрашивать блок до этого срока после OVERLOADED. */
    int      query_next;        /* Следующий источник поиска; QUERY не сбрасывает attempts. */
    uint64_t alert_tb;           // Последний запрос помощи по этому блоку, 0,1 мс.
    uint8_t alert_id[16], alert_peer[32], alert_lane; // UUID команды, адрес координатора, маска одной полосы.
    uint8_t alert_old[16];        // UUID заменяемой выдачи, отбрасываем запоздалый GUIDE.
    uint32_t alert_pos;           // Префикс при остановке. Если ожил, команда устарела.
    unsigned guided;              // Индекс нового поставщика плюс один, ноль вне переноса.
    uint64_t author_after;       // До этого момента приоритет у независимых ветвей, затем доступен резерв автора.
    uint8_t  author_tried;      /* Прямой fallback автора уже запускался. */
    uint8_t  wait_reason;       /* enum md_wait_reason; нехватка слота не расходует attempts. */
    uint8_t  clean_retry;       /* Однократный сброс смешанного/восстановленного префикса. */
    uint8_t  probing;           /* Пробный запрос после OVERLOADED; до первого прогресса. */
    uint8_t  wake_pending;      /* Один ещё не использованный сигнал слота узла. */
    uint8_t  verify_pending;    /* Целый локальный блок ждёт проверки без сетевого DONE. */
    uint8_t  cache_cleaned;     /* Файл убран после регистрации; можно снять запись подготовки. */
    uint8_t  cache_discard;     /* Повреждение во время сборки: удалить после её остановки. */
};

/* ── соединение с узлом-держателем ── */
struct media_download_peer {
    uint8_t ed[32];
    uint8_t connected;
    struct CONN_MGR_HANDLE* cm_handle; /* Один запрос на держателя; закрывается после DOWN/TIMEOUT или завершения загрузки. */
    uint8_t  pending_event;     /* CM event + 1; обработка отложена, чтобы open не вызывал рекурсивный pump. */
};

/* Запрос к общей загрузке. Отмена отмечается до завершения текущего callback прогресса. */
struct md_download_listener {
    struct md_download_listener* next;
    void (*done)(void*, int);
    void* arg;
    void (*progress)(void*, int, int);
    void* progress_arg;
    uint64_t manual_order;      /* Номер клика, ноль для фоновой подписки. */
    int cancelled;
};

#define MEDIA_DOWNLOAD_KEY_SIZE (sizeof(uint64_t) + 16)
/* ── внутреннее состояние загрузки (доступно для тестов) ── */
struct media_download {
    struct media_plan_leader leader; // Выбор автора сохраняется на всё вложение.
    uint64_t plan_start, plan_last, plan_session; // Срок первого ответа, время свежего ответа и локальное поколение.
    int plan_local; // При молчании координатора ведём поиск сами и продолжаем проверять его доступность.
    unsigned plan_tried; // Проверенные координаторы из super_nodes. Пустая роль возвращает обычный поиск.
    struct ll_entry* entry;     /* Владеющая запись; после удаления из индекса живёт до последнего refs. */
    unsigned refs;             /* Активная загрузка и обработчики, вызывающие пользовательские callbacks. */
    unsigned io_jobs;          /* Не освобождать резервации, пока worker читает/пишет. */
    struct media_destination* destination; // Исключительное право записи dest_path до terminal.
    uint8_t author_pubkey[32];  /* Точный ключ автора из БД, скопирован до начала загрузки. */
    uint64_t group_id;
    uint8_t  media_id[16];      /* Сразу после group_id, вместе образуют ключ индекса. */
    char     dest_path[1024];
    char     media_base[512];
    int      num_blocks;
    uint8_t* block_sigs;        /* num_blocks * 64 (Ed25519 подписи блоков) */
    uint8_t  content_hash[32];
    int64_t  file_size;
    int64_t  block_size;
    struct   media_download_block* blocks;  /* num_blocks */
    int      blocks_validated;
    uint64_t manual_order;      /* Первый активный ручной запрос, 0 для AUTO. */
    unsigned peer_limit;        /* Предел разных источников одного объекта. */
    uint8_t  backoff;           /* Есть история задержек после перегрузки или сетевого сбоя. */
    uint8_t  started;           /* Продолжаем начатый файл перед остальными фоновыми. */
    int      inflight;          /* Активные запросы и подключения. Один поставщик может обслуживать несколько UUID. */
    uint8_t  active;
    uint8_t  assembled;
    uint8_t  preparing, assembling, draining; /* Проверка кеша, сборка, неисправимый отказ блока. */
    uint64_t db_generation;     /* Captured runtime групп; SQL refs удерживают dl до callback, даже после cancel/destroy. */
    uint64_t group_epoch;       /* Регистрация группы, не меняется при смене маршрута. */
    int      err;
    uint8_t  super_nodes[10][32];
    int      super_count;
    uint8_t  announce_peer[32];     /* Адресат HAVE_BLOCK, независимый от текущего QUERY. */
    uint8_t  query_id[16];      /* UUID ожидающей попытки; поздние ответы игнорируются. */
    uint8_t  query_peer[32];
    uint64_t query_deadline_tb; /* 0 — нет ожидающего QUERY; чанки не меняют дедлайн. */
    int      query_count;
    int      query_blocks[MEDIA_QUERY_MAX_BLOCKS]; /* Индексы пачки в blocks, в порядке QUERY. */
    enum md_discovery_state discovery; /* Без суперузлов query_id и дедлайн общие для пачки. */
    uint8_t  discovery_index;   /* Позиция файла в маске ответа, неизменна до конца поиска. */
    uint8_t  discovery_files;   /* Исходное число файлов, включая отменённые. */
    uint8_t  discovery_count;   /* Число уникальных держателей полной копии. */
    uint64_t network_start_tb;  /* Конец проверки кеша, до поиска и ожидания слота. */
    uint64_t first_request_tb;  /* Первая попытка BLOCK_REQ по файлу. */
    uint64_t rx_bytes;          /* Принятые чанки, без восстановленного кеша и отброшенных дублей. */
    uint64_t last_rx_tb;        /* Приём последнего чанка любого блока файла. */
    uint64_t max_rx_gap_tb;     /* Наибольший интервал между чанками этого файла. */
    uint8_t  discovery_holders[MEDIA_QUERY_MAX_HOLDERS][32];
    void*    pump_timer;        /* Отложенная обработка CM; отменяется до освобождения dl. */
    void*    watchdog_timer;    /* Ближайший QUERY/простой блока/retry_at; отменяется до done_cb. */
    int      num_peers;
    struct md_pull checks[MD_SEARCH_MAX]; // UUID в полёте, не увеличивают inflight.
    uint64_t probe_timeout;               // Сглаженный запас на ответ по фактическому времени проб, 0.1 мс.
    struct md_comparison comparison;      // Не более одного параллельного замера на файл.
    uint64_t stable_until;               // После трёх побед приостановлены фоновые сравнения всего файла.
    int stable_block, stable_holder;      // Победитель, пока он продолжает отдавать данные.
    uint64_t compare_at;                  // Проверка альтернатив при одном или двух поставщиках, 0.1 мс.
    unsigned search_cursor;             // Начало следующего обхода блоков при общем лимите CHECK.
    uint64_t search_due;                  // Ближайшая повторная попытка поиска.
    struct md_pull extra[MD_MAX_PEERS]; // Параллельные участки того же блока.
    struct md_write* write_head, *write_tail; // Строго последовательная запись в media_async.
    unsigned queued_bytes;
    uint64_t status_at, changed_at; // Ближайшие отправки полного снимка.
    struct media_pkt_status reported;
    struct   media_download_peer peers[MD_MAX_PEERS];
    struct md_download_listener* listeners; /* Запросы, ожидающие эту загрузку. */
    int notifying;              /* Callback может отменить запрос или выгрузить всю загрузку. */
    struct UTUN_INSTANCE* inst;
};

/* Проверить адрес, поколение и принадлежность файла, принять рекомендации.
 * Вызывается для локальной доставки и для подписанных датаграмм. */
void media_download_plan(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                         const struct media_pkt_plan* plan, size_t len);
/* Вернуть маску подтверждённых входов этого блока, кроме входа от самого адресата.
 * -1 означает отсутствие активной загрузки, пригодной для предварительного резерва. */
int media_download_feed_reserved(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                                 const struct media_pkt_block_req* req);

/* Для учёта квоты в файловом worker. Возвращает записанные байты .blk без дыр и карты.
 * При отсутствии целой карты берёт размер файла по stat (длину обычного префикса). */
int64_t media_download_cached_bytes(const char* path, int64_t size);

/* Запустить непустой файл с корректной геометрией и массивами block_ids/block_sigs; блок до MEDIA_BLOCK_SIZE_MAX.
 * manual_order — 0 для AUTO, возрастающий номер запроса для MANUAL.
 * author_pubkey — 32 байта подтверждённого Ed25519 участника этой группы.
 * dest_path <1024, media_base <512 байт (UTF-8); назначение принадлежит общей базе БД, смена базы отклоняется.
 * Проверки идут до создания каталогов. 0 — принят: done_cb ровно один раз, возможно синхронно при ошибке старта;
 * Отсутствие источников переводит запрос в ожидание с периодическим повтором до отмены или удаления.
 * Совпадающий объект, манифест и путь присоединяют callback к текущей загрузке.
 * done_cb получает 0 при успехе, -1 при сбое, -2 при отмене, -3 при окончательной ошибке доступа или SHA-256.
 * -1 при запуске — отказ без done_cb. Аргументы callbacks заимствованы до done_cb.
 * Успех включает атомарную регистрацию блоков опубликованного файла в SQLite; общей транзакции ФС/БД нет.
 * Ошибка регистрации не удаляет опубликованный файл;
 * путь остаётся в media_preparations для удаления канала. Остальные поля result копируются до возврата.
 * После проверки кеша progress_cb получает число проверенных блоков и их общее количество, включая стартовые 0/N.
 * progress_cb может отменить загрузку и запустить новую с тем же media_id; done_cb старой загрузки
 * вызывается после возврата из progress_cb, когда её последний обработчик освободил контекст. */
int  media_download_start(struct UTUN_INSTANCE* inst, uint64_t group_id,
                          const struct media_index_result* result,
                          const char* dest_path, const char* media_base,
                          const uint8_t author_pubkey[32],
                          void (*done_cb)(void* arg, int err), void* done_arg,
                          void (*progress_cb)(void* arg, int blocks_done, int num_blocks), void* progress_arg,
                          uint64_t manual_order);

/* Поднять приоритет активной подписки с done_arg. Повторный клик сохраняет место в очереди. */
void media_download_promote(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t media[16], void* done_arg, uint64_t order);

/* Отменить всю загрузку media_id: block_id/chunk не используются. Отдельный CANCEL отправляется для каждой текущей попытки.
 * 0 — отменена, -1 — не найдена. done_cb(-2) после последнего удерживающего обработчика; повторной отмены/done нет. */
int  media_download_cancel(struct UTUN_INSTANCE* inst,
                           const uint8_t* media_id, const uint8_t* block_id, uint32_t chunk);

/* Отмена всей загрузки в конкретной группе либо одного запроса по done_arg.
 * Для отдельного запроса done_cb получает -2; общий transfer живёт, пока есть запросы. */
int media_download_cancel_group_object(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t media_id[16]);
int media_download_unsubscribe(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t media_id[16], void* done_arg);

/* Router закрыл group/peer: отменить его CM, отложить failover активных попыток; callbacks загрузки здесь не вызываются. */
void media_download_peer_closed(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]);

struct media_pkt_block_req;
/* Полосы одного активного входа с хотя бы одной готовой частью ready.
 * Исключает встречную выдачу поставщику и незавершённое сравнение. */
unsigned media_download_feed(const struct media_block_source* source, const uint8_t peer[32], unsigned ready);

/* Поставщик для обхода при перегрузке либо NULL. Прямой вход от автора не снимаем. Адрес действует до следующей смены окна. */
const uint8_t* media_download_upstream(const struct media_block_source* source, unsigned lane);

/* Сообщить автору об исходящем запросе id узла peer на полосы mask.
 * acked — известные позиции получателя, NULL снимает указанные полосы. */
void media_download_seed_report(const struct media_block_source* source, const uint8_t peer[32], const uint8_t id[16],
                                unsigned mask, const struct md_piece_map* acked);

/* Целевой запрос состояния обрабатываем только от автора или действующего суперузла.
 * GUIDE принимаем по UUID собственной тревоги. Обе операции обходятся без DATA. */
struct media_block_source* media_download_path_source(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                                                      const struct media_pkt_cancel* msg, int super);
void media_download_path_guide(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                               const struct media_pkt_path_guide* guide, int super);

/* Принять PREPARE, READY или COMMIT для одного переноса. Длина проверена диспетчером. */
void media_download_seed_link(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                              const struct media_pkt_seed_link* link);
/* Погасить разовое разрешение от автора для точного запроса peer, вернуть 1 при совпадении. */
int media_download_seed_granted(struct media_block_source* source, const uint8_t peer[32], const struct media_pkt_block_req* req);

/* Подтверждение резерва выбранного поставщика. Действует только для живого UUID и запрошенных полос. */
void media_download_granted(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], const struct media_pkt_block_req* grant);

/* Прямое приглашение от автора. Проверяем принадлежность UUID текущей загрузке до CHECK. */
void media_download_seed_help(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32], const struct media_pkt_cancel* msg);

/* Снять входящие полосы после оповещения всех их получателей. Возвращает снятую маску. */
unsigned media_download_yield(struct media_block_source* source, unsigned mask);

/* Входящий запрос участника группы. Добавить peer в поиск, если у него
 * может быть следующая часть одной из наших полос. Указатели не сохраняются. */
void media_download_observe_request(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32],
                                    const struct media_pkt_block_req* req);

/* Разбудить одну загрузку для peer. group=0 при локальном освобождении слота,
 * иначе проверяется членство отправителя SLOT_READY в указанной группе. */
void media_download_slot_ready(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]);

/* Снять испорченный блок, если этот путь принадлежит активной загрузке. 1 — владелец обработал. */
int media_download_invalidate_cache(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t media[16], uint32_t chunk, const char* path);

/* Отложить failover после потери живого BGP-пути к автору; group принадлежит топологии. */
void media_download_route_changed(struct TOPO_GROUP* group, const uint8_t ed[32], int event, void* arg);

/* ── handlers for incoming data, called from md_etcp_recv dispatch ── */
/* Полный ответ пачки. group_id/from_ed — из router; несовпадающие/истёкшие попытки игнорируются.
 * Повреждённый пакет не меняет состояние; ошибка поиска продолжает обход источников.
 * Может завершить загрузку и вызвать done_cb; после возврата прежний dl может быть освобождён. */
void media_download_handle_query_resp(struct UTUN_INSTANCE* inst,
                                      uint64_t group_id, const uint8_t from_ed[32], const uint8_t* data, size_t len);

/* Обрабатывает отклик держателя на текущую групповую рассылку; может завершить загрузку. */
void media_download_handle_discovery_offer(struct UTUN_INSTANCE* inst, uint64_t group_id,
    const uint8_t from_ed[32], const uint8_t* data, size_t len);

/* group_id/from_ed берутся из router. Длина/состояние/блок/chunk/UUID проверяются до записи и прогресса.
 * Повреждение текущей попытки меняет держателя, локальная ошибка завершает загрузку.
 * Чужие и устаревшие пакеты игнорируются; обработчики могут завершить загрузку синхронно. */
void media_download_handle_chunk(struct UTUN_INSTANCE* inst,
                                 uint64_t group_id, const uint8_t from_ed[32], const uint8_t* data, size_t len);

void media_download_handle_done(struct UTUN_INSTANCE* inst,
                                uint64_t group_id, const uint8_t from_ed[32], const uint8_t* data, size_t len);

void media_download_handle_overloaded(struct UTUN_INSTANCE* inst,
                                      uint64_t group_id, const uint8_t from_ed[32], const uint8_t* data, size_t len);

void media_download_handle_relay_full(struct UTUN_INSTANCE* inst,
                                      uint64_t group_id, const uint8_t from_ed[32], const uint8_t* data, size_t len);

/* ── conn_mgr callback (non-static for test visibility) ── */
struct CONN_MGR_HANDLE;
enum conn_mgr_event;
void md_dl_conn_cb(struct CONN_MGR_HANDLE* h, const uint8_t ed[32], uint64_t group_id,
                    enum conn_mgr_event event, void* arg);

/* ── тестовые хуки (для детерминированных юнит-тестов с «фейковым» временем) ──
 *  md_dl_check_stall  — обработать QUERY/простой/ожидание, запустить готовые блоки; 0 / -1 (нужен finish).
 *  md_dl_failover_block — переход блока к следующему держателю: 0, включая DONE/FAILED и ожидание новых держателей;
 *                         -1 — исчерпаны попытки или локальная ошибка; занятые peer-слоты возвращают 0.
 *  md_dl_dump         — дамп состояния загрузки в лог (DEBUG_CATEGORY_MEDIA). */
int  md_dl_check_stall(struct media_download* dl, uint64_t now_tb);
int  md_dl_failover_block(struct media_download* dl, int bi, uint64_t now_tb);
void md_dl_dump(struct media_download* dl);

#ifdef __cplusplus
}
#endif
#endif
