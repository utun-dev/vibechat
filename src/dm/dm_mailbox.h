/*
 * Доставка DM через суперузел S. Автор A держит исходящее сообщение до подписанной квитанции
 * каждого устройства B. Прямой приём не создаёт строк на S. Принятый текст не имеет TTL.
 * Для хранения вызвать dm_mailbox_put. Приём, повторы и освобождение выполняет сам сервис.
 *
 * Ключ доставки — полные Ed25519 A и B и seq автора. Проверяем также беседу и SHA256 тела.
 * У A до двух назначений на доставку, включая неизвестный исход. У S на ключ одно тело
 * или одна квитанция. Завершение подтверждается только после фиксации результата на A.
 * Пары A/S и S/B выбирают допущенные группы независимо. Новое размещение требует supernode=yes.
 * Отзыв роли не запрещает закрытие через действующий допущенный маршрут. Пакеты подписаны router.
 *
 * ETCP_RT_ID_DM_MAILBOX, числа native-endian, ключи по 32 байта.
 * fact = [conv:8][seq:8][recipient_ed:32][SHA256(message):32], ticket = [fact][token:16].
 * A → S OFFER(fact), S → A GRANT(ticket) либо прежний STORED(fact) или RECEIPT(184).
 * A записывает назначение до PUT(token,recipient_ed,message). S принимает новую запись
 * только с одноразовым разрешением текущего запуска. FULL(ticket) после отката даёт паузу 30 с.
 * S → B DELIVER(message). После commit B → S RECEIPT, S заменяет тело на квитанцию и передаёт A.
 * A → S FINAL(квитанция B), S → A CLOSED(fact). Повтор FINAL не требует строки на S.
 * A → S CHECK(ticket) отзывает это разрешение и запрашивает состояние. EMPTY(ticket) освобождает
 * только указанную попытку. Таймер обрабатывает сообщения, квитанции и назначения отдельными пачками.
 * MEDIA_REQUEST(recipient_ed,file-message) регистрирует отдельную задачу хранения файла.
 * MEDIA_FULL(fact) откладывает новые запросы этому S на 30 с и не меняет очередь текста.
 * Квитанция сообщения не подтверждает скачивание или открытие файла.
 *
 * SQL и подписи выполняются в worker по собственным копиям. Ответ об успехе только после commit.
 * Stop отменяет ожидающую работу и поздние ответы. Ядро живёт до завершения всех запросов БД.
 */
#ifndef DM_MAILBOX_H
#define DM_MAILBOX_H

#include <stdint.h>
#include <stddef.h>

#define MB_RECIPIENT_SIZE 32
#define MB_STORED_RECIPIENT_OFF 16
#define MB_STORED_HASH_OFF (MB_STORED_RECIPIENT_OFF + MB_RECIPIENT_SIZE)
#define MB_STORED_SIZE (MB_STORED_HASH_OFF + 32)
#define MB_TOKEN_SIZE 16
#define MB_TICKET_SIZE (MB_STORED_SIZE + MB_TOKEN_SIZE)

enum dm_mail_command {
    MB_PUT=1, MB_DELIVER, MB_RECEIPT, MB_STORED, MB_MEDIA_REQUEST,
    MB_OFFER, MB_GRANT, MB_FULL, MB_FINAL, MB_CLOSED, MB_CHECK, MB_EMPTY, MB_MEDIA_FULL
};

struct UTUN_INSTANCE;

#ifdef __cplusplus
extern "C" {
#endif

/* Все API в uasync. init после chat_core_init, с живыми БД/ua/router ядра:
 * создаёт media-координатор и таймер независимо от dm_core_init;0=успех,-1=ошибка.
 * Для RW worker общая схема уже проверена ядром, legacy SQLite не требуется и SQL здесь не выполняется.
 * Сброс сроков сохранённых media-заданий входит в первую транзакцию таймера. Legacy сам проверяет таблицы.
 * destroy отменяет таймеры/сетевые обработчики и сохраняет очередь/квитанции в SQLite.
 * Вызывать после остановки dm_media, до chat_core_destroy; inst=NULL допустим для destroy. */
int  dm_mailbox_init(struct UTUN_INSTANCE* inst);
void dm_mailbox_destroy(struct UTUN_INSTANCE* inst);

/* Предложить S хранение очередного сообщения. GRANT повторно проверяется по активной записи outbox.
 * На RW backend копирует тело и ставит READ: подпись, точный outbox/адресат и видимость проверяются в DB worker.
 * Затем uasync заново выбирает допущенного S и маршрут. Stop запрещает позднюю отправку.
 * 0=попытка передана async-движку; ошибка SQL/FULL/сети логируется, outbox остаётся для повтора таймером.
 * На READONLY/RAM backend 0 означает отправку предложения либо наличие действующих назначений.
 * До квитанции получателя источник сохраняет сообщение в постоянной очереди отправки.
 * recipient_ed — публичный Ed25519 получателя; msg/len — полное подписанное тело dm_core.
 * Выбирается первый доступный S по группам и node_id внутри группы; author/recipient исключаются.
 * -1 при ошибке, отсутствии доступного S или заполненной очереди транспорта; локальную очередь создаёт вызывающий. */
int dm_mailbox_put(struct UTUN_INSTANCE* inst, const uint8_t recipient_ed[32], const uint8_t* msg, size_t msg_len);

/* Заказать на S хранение файла из подписанного сообщения msg/msg_len для recipient.
 * Выбор S тот же, что у put; очередь текстового сообщения не меняется.
 * RW: собственная копия, проверка подписи и точной видимой исходящей dm_files в READ worker, затем отправка в uasync.
 * 0=попытка передана async-движку (legacy: принята транспортом),-1=неверный запрос/OOM (legacy: также нет S).
 * Ошибки поздней проверки/очереди/сети логируются; вызывающий повторяет запрос до подтверждения. */
int dm_mailbox_store_file(struct UTUN_INSTANCE* inst, const uint8_t recipient[32], const uint8_t* msg, size_t msg_len);

/* После commit описания файла вернуть квитанцию сообщения автору и выдавшему OFFER узлу.
 * Не подтверждает скачивание файла. Входные байты заимствованы только на время вызова в uasync. */
void dm_mailbox_offer_receipt(struct UTUN_INSTANCE* inst, const uint8_t issuer[32], const uint8_t* receipt);

#ifdef __cplusplus
}
#endif
#endif /* DM_MAILBOX_H */
