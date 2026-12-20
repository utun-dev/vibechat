/* dm_mailbox_store — SQL непрозрачной очереди S без instance, сети и uasync.
 * Caller открывает WRITE, передаёт скопированный пакет и публикует результат после commit.
 * SQLite-указатели не выходят из функций; ошибка не оставляет частичный результат. */
#ifndef UTUN_DM_MAILBOX_STORE_H
#define UTUN_DM_MAILBOX_STORE_H
#include <sqlite3.h>
#include "dm_core.h"
#include "dm_mailbox.h"
#ifdef __cplusplus
extern "C" {
#endif

struct dm_mail_limits {
    int64_t bytes, jobs; /* Общий предел S. На автора и на ожидающего получателя отводится до четверти. */
    int full;            /* Установлен только при штатном отказе по квоте, caller обязан откатить WRITE. */
};
/* Получить снимок настроек в uasync перед передачей работы в SQL worker. */
struct dm_mail_limits dm_mail_limits_read(struct UTUN_INSTANCE* inst);
/* Только для новых записей в WRITE. Оставить запас под WAL и недокачанные файлы.
 * SQLITE_OK, SQLITE_CONSTRAINT с full=1 при нехватке места либо ошибка проверки. */
int dm_mail_disk_room(sqlite3* db, struct dm_mail_limits* limits);
/* Проверить новый объём внутри WRITE после добавления задания. На точном повторе не вызывать.
 * Возврат SQLITE_OK, SQLITE_CONSTRAINT при full или код ошибки SQLite. */
int dm_mail_quota(sqlite3* db, struct dm_mail_limits* limits, const uint8_t sender[32], const uint8_t recipient[32]);

struct dm_mail_receipt_update {
    uint64_t author, recipient, seq; /* Проверенные подписанные ID для ответа после commit. */
    int removed, known;             /* Удалено тело; назначение найдено (включая повтор квитанции). */
};
/* В открытом WRITE проверить подписанный ACK и заменить совпавшее тело квитанцией.
 * Неизвестный ACK не создаёт строку и не пересылается. Конфликт возвращает SQLITE_AUTH.
 * SQLITE_OK/AUTH либо точный положительный SQL-код. out обязателен и пуст при отказе; commit у caller. */
int dm_mail_receipt_apply(sqlite3* db, const uint8_t receipt[DM_RECEIPT_SIZE], struct dm_mail_receipt_update* out);

#define DM_MAIL_BATCH_MAX 32
struct dm_mail_reply {
    uint8_t node[32], cmd; /* Адресат и команда после commit. */
    uint8_t data[DM_RECEIPT_SIZE]; /* Квитанция, её реквизиты или запрос сверки. */
    size_t size;
};
struct dm_mail_control {
    uint8_t self[32], peer[32]; /* Локальный ключ и подписавший пакет сосед. */
    uint8_t cmd, input[DM_RECEIPT_SIZE]; /* Команда и проверенная длина её данных. */
    int64_t now, max_jobs; /* Момент резервирования и предел локальных назначений A. */
    int released; /* Ответ сопоставлен с текущим назначением и снял его. */
    struct dm_mail_reply reply; /* cmd=0, если ответ не нужен. */
    uint8_t* put; /* Только GRANT: копия PUT для отправки после commit. Освобождает caller через u_free. */
};
/* WRITE для сверки, выдачи/приёма разрешения и завершения. Вернёт SQLITE_OK либо код отказа.
 * Указатели результата не заимствуют память SQLite. При rollback ничего не публиковать. */
int dm_mail_control_write(sqlite3* db, struct dm_mail_control* control);
struct dm_mail_delivery {
    uint8_t recipient[32], author[32]; /* Полные публичные ключи Ed25519 из сохранённого PUT. */
    uint64_t seq; /* Первичный ключ неизменяемой pending-копии. */
    uint8_t* body;                   /* Собственная копия тела, освобождается dm_mail_batch_clear. */
    size_t size;                    /* Размер body, не больше DM_BODY_MAX. */
};
struct dm_mail_batch {
    int64_t now;                    /* Frozen время отправки; следующая попытка через5 секунд. */
    unsigned count;                 /* Число собственных записей, до32; перед claim должно быть0. */
    struct dm_mail_delivery items[DM_MAIL_BATCH_MAX];
    unsigned replies; /* Независимый бюджет повторов для квитанций и закрытия. */
    struct dm_mail_reply reply[2 * DM_MAIL_BATCH_MAX];
};
/* В открытом WRITE скопировать до32 готовых сообщений и перенести retry_at на now+5.
 * Дополнительно взять до 32 квитанций S и до 32 сверок/завершений A.
 * batch обязателен, count=replies=0; now=0..INT64_MAX-20. Отправлять items и reply только после commit.
 * SQLITE_OK либо точный SQL-код; при ошибке items очищены, rollback выполняет caller. */
int dm_mail_batch_claim(sqlite3* db, struct dm_mail_batch* batch);

/* Освободить все скопированные тела и обнулить count/items; now сохраняется. NULL допустим.
 * Вызвать после результата commit, в том числе при отказе commit/остановке; без SQL. */
void dm_mail_batch_clear(struct dm_mail_batch* batch);
#ifdef __cplusplus
}
#endif
#endif
