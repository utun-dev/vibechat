/* db_sync связывает активные группы CHAT с транспортом личного журнала.
 * Runtime используется из uasync; SQL-функции принимают соединение владельца транзакции. */
#ifndef DB_SYNC_H
#define DB_SYNC_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>

struct UTUN_INSTANCE;
struct ETCP_CONN;
struct DB_SYNC_INSTANCE;
struct sqlite3;

// etcp service ID: ETCP_ID_DB_SYNC (etcp_bind, см. etcp_api.h)

/* Максимальная длина подписанного тела. Транспортный буфер также учитывает identity и подпись. */
#define DB_SYNC_SCOPE_OFF 1 /* Ed25519 группы. */
#define DB_SYNC_TYPE_OFF 33
#define DB_SYNC_HEADER_SIZE 34
#define DB_SYNC_MESSAGE_MAX 4000

struct db_message_revision {
    uint8_t nonce[16];       /* Случайность создания, неизменна во всех версиях. */
    uint8_t generation[32];  /* Подписанное поколение членства автора; неизменно для сообщения. */
    uint64_t ver;           /* Номер блока участника, 1..INT64_MAX. */
    uint64_t edited_at;     /* Unix ms последней правки;0 у создания (в CHAT создание может иметь ver>1). */
};
/* Frozen параметры SQL-only записи. Runtime получает snapshot один раз перед dispatch. */
struct db_sync_scope {
    uint64_t group_id; /* Локальный маршрутный индекс для публикации результата. */
    char channel[65]; /* Полный ключ группы для SQL и Merkle. */
    uint64_t instance_id; /* Uasync token регистрации истории; guard отличает remove/rejoin того же group_id. */
};
struct db_sync_record {
    int action; /* CHAT: тип действия; версия и подпись принадлежат блоку member_log. */
    uint64_t timestamp, author, local_id; /* Подписанные время/автор и зарезервированный локальный номер строки. */
    struct db_message_revision revision; /* Версия, nonce и поколение допуска автора. */
    const char* data;  /* Неизменяемое тело, size байт; заимствовано только до возврата SQL helper. */
    size_t size;
    const char* local_attrs; /* Локальный NUL JSON либо NULL; не передаётся в подпись/сеть. */
    uint8_t signature[64], message_id[32]; /* Подпись на входе; message_id вычисляется SQL helper. */
    uint8_t author_ed[32]; /* Проверенный ключ из записи истории. */
    int result, changed, updated; /* Выход:0=новая/правка,1=повтор,-2=неверная/конфликт; changed=контент/индекс. */
};
/* Uasync: скопировать параметры регистрации без SQL. 0/-1. */
int db_sync_scope_snapshot(struct DB_SYNC_INSTANCE* si, struct db_sync_scope* out);

/* Uasync: зарезервировать время и сохранить параметры регистрации. 0/-1. */
int db_sync_record_reserve(struct DB_SYNC_INSTANCE* si, struct db_sync_scope* scope, struct db_sync_record* record);

/* message_id v5: SHA256 времени, Ed25519 автора, nonce и поколения допуска с привязкой к ключам группы.
 * group — локальный номер для проверки аргументов. 0/-1; без SQL. */
int db_sync_message_id(uint64_t timestamp, const uint8_t author[32],
    const struct db_message_revision* revision, uint8_t id[32]);
// Ed25519 signature size
#define DB_SIG_SIZE           64

// Создать контекст и учесть db_sync_enabled из конфига. 0/-1.
int  db_sync_init(struct UTUN_INSTANCE* inst);

// Включить ранее созданный модуль независимо от флага конфига. Повтор допустим; 0/-1.
int db_sync_enable(struct UTUN_INSTANCE* inst);

// Отменить таймеры/обмен, снять обработчики; общую SQLite не закрывает.
void db_sync_destroy(struct UTUN_INSTANCE* inst);

/* Uasync перед media drain: остановить таймеры/новую работу и позднюю публикацию без SQL/освобождения SI.
 * Повтор допустим; db_sync_enable снимает quiesce при следующем запуске чат-сервиса. */
void db_sync_quiesce(struct UTUN_INSTANCE* inst);

/* SQL-результат подготовки CHAT, без runtime-указателей. */
struct db_sync_bootstrap {
    char channel[65]; /* Полный ключ группы. */
    uint8_t wait_own; /* При JOIN удерживать неподписанные команды ещё до первого READY. */
};
/* SQL-owner: проверить тип группы и подготовить регистрацию. Возвращает код SQLite. */
int db_sync_instance_prepare(struct sqlite3* db, const char* channel, struct db_sync_bootstrap* out);

/* Uasync после commit: зарегистрировать подготовленную группу. NULL при отказе. */
struct DB_SYNC_INSTANCE* db_sync_instance_activate(struct UTUN_INSTANCE* inst, const struct db_sync_bootstrap* prepared);

// Остановить сверку группы и освободить её runtime.
void                     db_sync_instance_remove(struct DB_SYNC_INSTANCE* si);

// Заимствованный указатель по group_id; действителен до remove/destroy, NULL если нет.
struct DB_SYNC_INSTANCE* db_sync_instance_find(struct UTUN_INSTANCE* inst, uint64_t group_id);

// Локальный индекс маршрутизации. Возвращает 0 при si==NULL.
uint64_t db_sync_instance_group_id(struct DB_SYNC_INSTANCE* si);
const char* db_sync_instance_channel(struct DB_SYNC_INSTANCE* si);

/* Runtime/noSQL: передать пакет журнала текущему READY-пиру;0/-1. */
/* SQL/WRITE: ACK проекции конкретной версии от текущего допущенного пира; SQLITE_OK/код. */
int db_sync_journal_ack_write(struct sqlite3* db,const char* channel,const uint8_t self[32],const uint8_t message[32],uint64_t ver,const uint8_t peer[32]);
void db_sync_journal_synchronized(struct UTUN_INSTANCE* inst,const char* channel,const uint8_t peer[32]);

/* Uasync: отдельная сверка при каждом READY. peer — ключ Ed25519 подключённого узла.
 * После COMMIT передать результат проверки записи SQLite, потеря соединения успехом не считается. */
void db_sync_own_begin(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t peer[32]);
void db_sync_own_finish(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t peer[32], int status);
/* confirmed=1 — после последней страницы продолжить очередь, когда все проверки завершены.
 * confirmed=0 — отменить неподписанные действия в конфликтующей группе. */
void db_sync_own_decision(struct UTUN_INSTANCE* inst, const char* channel, int confirmed);
void db_sync_own_peer_down(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t peer[32]);
int db_sync_own_syncing(struct UTUN_INSTANCE* inst, const char* channel);
int db_sync_own_checked(struct UTUN_INSTANCE* inst, const char* channel);
/* Отложить личную запись до конца начальной сверки. 1 — callback сохранён, 0 — можно выполнить,
 * -1 — очередь недоступна. Callback получает resume=0 при отмене, обрыве сверки или конфликте. */
typedef void (*db_sync_own_write_fn)(void* arg, int resume);
int db_sync_own_defer(struct UTUN_INSTANCE* inst, const char* channel, db_sync_own_write_fn run, void* arg);
int db_sync_journal_send(struct UTUN_INSTANCE* inst,const char* channel,const uint8_t peer[32],uint8_t type,const uint8_t* data,size_t size);

/* Runtime/noSQL: опубликовать уже committed строку потребителям, без старой сетевой рассылки. */
void db_sync_project_committed(struct UTUN_INSTANCE* inst,const char* channel,const struct db_sync_record* record,int initial,int updated);

// Callback после вставки/обновления. updated=1 заменяет строку без нового unread/звука.
// author_ed — проверенный ключ автора, заимствован до возврата. Числовое поле используется локальными callbacks истории.
// initial_sync = 1 при догрузке журнала, 0 для live-PUSH и локальной вставки.
// Вызов после commit: для страниц отложен до выхода из обработчика Merkle.
typedef void (*db_sync_insert_cb)(struct DB_SYNC_INSTANCE* si,
                                   const uint8_t message_id[32],
                                   uint64_t record_timestamp,
                                   const char* json_data, size_t len,
                                   uint64_t author_node_id, const uint8_t author_ed[32], int initial_sync, int updated, void* arg);
void     db_sync_set_insert_cb(struct DB_SYNC_INSTANCE* si, db_sync_insert_cb cb, void* arg);

// Per-(chat,peer) «play sound on message» flag: sound_off + sleeping peer → throttled.
/* Принять настройку от допущенного пира до/после синхронизации истории; отказ не создаёт состояние пира. */
void db_sync_set_peer_sound(struct UTUN_INSTANCE* inst, uint64_t group_id, const uint8_t peer_node_id[32], int sound_on);

/* Runtime/noSQL: политика паузы и sleep/sound журнала, независимо от индекса сообщений для общего обмена контентом;1/0. */
int db_sync_journal_can_run(void* inst, const char* channel, struct ETCP_CONN* conn);

// После sleep/sound переоценить работу истории; после изменения MEMBERS также повторить ожидание общих ключей.
void db_sync_peer_policy_changed(struct ETCP_CONN* conn);

/* Диагностика локального кеша и Merkle-корня личных журналов. */
uint32_t db_sync_count(struct DB_SYNC_INSTANCE* si);
int db_sync_read_root(struct DB_SYNC_INSTANCE* si, uint8_t root[32]);

// Глобальная подписка на подтверждённый полный Merkle-корень истории; callback может удалить подписку/канал.
typedef void (*db_sync_done_fn)(struct DB_SYNC_INSTANCE* si, const uint8_t peer_ed[32], void* arg);
// 0 — подписан/та же пара уже подписана,-1 — отказ без изменения списка.
int db_sync_add_done_cbk(struct UTUN_INSTANCE* inst, db_sync_done_fn fn, void* arg);
void db_sync_remove_done_cbk(struct UTUN_INSTANCE* inst, db_sync_done_fn fn, void* arg);

#ifdef __cplusplus
}
#endif
#endif // DB_SYNC_H
