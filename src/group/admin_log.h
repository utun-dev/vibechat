/* Подписанный административный журнал группы. Кодек сохраняет точные байты JSON.
 * Хранилище проверяет продолжение и порядок веток. Проекцию прав ведёт вызывающая модель
 * в той же SQLite WRITE. Runtime получает новое состояние только после COMMIT. */
#ifndef UTUN_ADMIN_LOG_H
#define UTUN_ADMIN_LOG_H
#include <stddef.h>
#include <stdint.h>
#include <sqlite3.h>

#define ADMIN_LOG_HEADER_SIZE 254u
#define ADMIN_LOG_SIGNATURE_SIZE 64u
#define ADMIN_LOG_BODY_MAX (64u * 1024u)
#define ADMIN_LOG_ORIGINAL_FRAME_MAX (ADMIN_LOG_HEADER_SIZE + ADMIN_LOG_BODY_MAX + ADMIN_LOG_SIGNATURE_SIZE)
#define ADMIN_LOG_TRANSFER_BODY_MAX (2u * ADMIN_LOG_ORIGINAL_FRAME_MAX + 13u)
#define ADMIN_LOG_FRAME_MAX (ADMIN_LOG_HEADER_SIZE + ADMIN_LOG_TRANSFER_BODY_MAX + ADMIN_LOG_SIGNATURE_SIZE)

enum admin_log_action {
    ADMIN_LOG_GENESIS = 1,
    ADMIN_LOG_BEGIN,
    ADMIN_LOG_END,
    ADMIN_LOG_JOIN,
    ADMIN_LOG_LEAVE,
    ADMIN_LOG_EXCLUDE,
    ADMIN_LOG_PROOF,
    ADMIN_LOG_MEMBER_FLAGS,
    ADMIN_LOG_ADMIN_RIGHTS,
    ADMIN_LOG_POLICY,
    ADMIN_LOG_GROUP_INFO,
    ADMIN_LOG_GROUP_AVATAR,
    ADMIN_LOG_MESSAGE_EDIT,
    ADMIN_LOG_MESSAGE_DELETE,
    ADMIN_LOG_CUTOFF,
    ADMIN_LOG_TRANSFER
};

struct admin_log_record {
    uint8_t group[32], signer[32], subject[32]; /* Ed25519 группы, подписанта и участника. */
    uint64_t seq, timestamp, prev_seq;         /* Порядок задаёт seq, timestamp хранится в микросекундах. */
    uint64_t tx_start;                         /* Подписанный seq BEGIN либо ноль у отдельной записи. */
    uint64_t cut_seq;                          /* Номер личного блока. Нуль означает начало журнала. */
    uint8_t cut_hash[32];                      /* SHA-256 личного блока или нули при cut_seq=0. */
    uint16_t action;                           /* Значение из admin_log_action. */
    uint8_t prev_signature[64], signature[64]; /* Подписи предшественника и этой записи. */
    const uint8_t* body;                       /* Точные байты JSON, без завершающего NUL. */
    size_t body_size;
};

struct admin_log_frame {
    const uint8_t* data;
    size_t size;
};

struct admin_log_head {
    uint64_t seq;
    uint8_t signature[64]; /* Пустой журнал имеет seq=0 и нулевую подпись. */
};

struct admin_log_cursor {
    uint64_t seq;   /* Номер следующей записи. Начальное значение — 1. */
    uint32_t offset; /* Смещение в подписанных байтах записи. */
};

struct admin_log_probe {
    struct admin_log_head local, remote; /* Закреплённые при начале головы. */
    uint64_t same, different;            /* Границы двоичного поиска. */
    uint64_t query;                      /* Позиция для пира. Ноль завершает поиск. */
    uint64_t common;                     /* Последняя общая граница полной транзакции. */
};

enum admin_log_proof_kind { ADMIN_LOG_PROOF_FORK = 1, ADMIN_LOG_PROOF_TIME };

struct admin_log_projection {
    /* Применить запись по текущей проекции предшественника. Право проверяет модель. */
    int (*apply)(sqlite3* db, const struct admin_log_record* record, void* context);
    /* Откатить одну запись после отката всех следующих. Заголовки begin/end передаются тоже. */
    int (*undo)(sqlite3* db, const struct admin_log_record* record, void* context);
    /* Перед откатом сохранить кандидатов на перенос из проверенного хвоста после boundary. */
    int (*preserve)(sqlite3* db, const uint8_t group[32], uint64_t boundary);
    void* context;
};

/* Подписать и закодировать запись. size задаёт ёмкость, при успехе содержит длину. Код SQLite. */
int admin_log_sign(const struct admin_log_record* record, const uint8_t seed[32], uint8_t* wire, size_t* size);

/* Проверить wire, привязку к ожидаемой группе и подпись. Поле body заимствует wire. Код SQLite. */
int admin_log_decode(const struct admin_log_frame* frame, const uint8_t group[32], struct admin_log_record* out);

/* Проверить JSON подписанной записи перед применением, включая уникальность ключей. */
int admin_log_validate_body(sqlite3* db, const struct admin_log_record* record);

/* Сравнить первые расходящиеся записи. Положительный результат означает победу first. */
int admin_log_preference(const struct admin_log_record* first, const struct admin_log_record* second);

/* Прочитать голову победившей ветки. Код SQLite. */
int admin_log_head(sqlite3* db, const uint8_t group[32], struct admin_log_head* out);

/* Прочитать точную запись победившей ветки. SQLITE_NOTFOUND при пропуске, size — ёмкость и длина. */
int admin_log_get(sqlite3* db, const uint8_t group[32], uint64_t seq, uint8_t* wire, size_t* size);

/* Получить подпись позиции для двоичного поиска и последнюю завершённую границу не позже seq.
 * seq=0 означает пустой префикс. SQLITE_NOTFOUND при отсутствующей позиции. */
int admin_log_position(sqlite3* db, const uint8_t group[32], uint64_t seq, struct admin_log_head* out, uint64_t* boundary);

/* Прочитать страницу от cursor до закреплённой головы в открытом снимке SQLite.
 * Фрагменты идут по порядку: seq:8BE, offset:4BE, full_size:4BE, size:2BE, payload.
 * На входе *size — ёмкость. На успехе — размер страницы, next — курсор продолжения.
 * SQLITE_BUSY при смене закреплённой ветки. */
int admin_log_page(sqlite3* db, const uint8_t group[32], const struct admin_log_head* pinned, struct admin_log_cursor cursor,
    uint8_t* wire, size_t* size, struct admin_log_cursor* next);

/* Начать сверку с объявленной удалённой головой. Результат запроса передаётся в probe_reply.
 * При совпадении голов или пустом журнале общий префикс известен сразу. */
int admin_log_probe_begin(sqlite3* db, const uint8_t group[32], const struct admin_log_head* remote, struct admin_log_probe* probe);

/* В открытом снимке SQLite. Ответ относится к тому же пиру и закреплённой удалённой голове.
 * Смена локальной ветки даёт SQLITE_BUSY.
 * Совпадение служит только для выбора начала загрузки. Хвост отдельно проверяется admin_log_update. */
int admin_log_probe_reply(sqlite3* db, const uint8_t group[32], struct admin_log_probe* probe, const struct admin_log_head* reply);

/* Проверить и применить полный хвост после common_seq, включая границы транзакций.
 * Требует WRITE caller. Модель получает apply/undo в savepoint. При ошибке caller откатывает WRITE.
 * SQLITE_OK с changed=0 означает совпавший или проигравший хвост. */
int admin_log_update(sqlite3* db, const uint8_t group[32], uint64_t common_seq,
    const struct admin_log_frame* frames, size_t count, const struct admin_log_projection* projection, int* changed);

/* Проверить доказательство личного журнала. FORK использует parent и двух потомков,
 * parent=NULL допустим для seq=1. TIME использует first/second как родителя и потомка.
 * SQLITE_OK возвращает первый недопустимый seq. */
int admin_log_verify_member_proof(const uint8_t group[32], const uint8_t subject[32], enum admin_log_proof_kind kind,
    const struct admin_log_frame* parent, const struct admin_log_frame* first, const struct admin_log_frame* second,
    uint64_t* invalid_from);

#endif
