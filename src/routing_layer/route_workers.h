/* Параллельная обработка SVC_ROUTE. Только uasync создаёт пул, выдаёт задания и принимает
 * завершения. У потока два места, включая текущую работу. Пока есть результаты,
 * новые задания не принимаются. Все буферы и сами задания живут до возврата владельцу. */
#ifndef UTUN_ROUTE_WORKERS_H
#define UTUN_ROUTE_WORKERS_H

#include "route_crypto.h"
#include "secure_channel.h"

struct route_workers;
struct UASYNC;

struct route_task {
    struct route_task* completed_next; // Цепочка результатов одной доставки.
    struct posted_task* notification;  // Неиспользованный резерв освобождается с заданием.
    const uint8_t* input;              // Каноническая кодограмма, неизменна до завершения.
    size_t input_len;
    uint8_t peer_x[32], peer_ed[32];   // Проверенные владельцем ключи.
    enum route_crypto_format format;
    uint8_t mode, rx;                  // Биты SIGN/ENCRYPT и направление (1 = decode).
    uint8_t* output;                   // При успехе освобождает владелец через u_free.
    size_t output_len;
    uint8_t flags;                     // Проверенные RX-флаги.
    int status;                        // Ноль при успехе.
    uint64_t queued_us, finished_us;   // Отдельно измеряем ожидание потока и uasync.
    uint64_t signature_us, cipher_us;  // Подпись/проверка и обработка тела с поиском ключа.
    unsigned worker;                   // Индекс исполнителя от нуля.
};

struct route_codec {
    struct SC_MYKEYS* keys;            // Неизменная пара X25519 владельца пула.
    const uint8_t* secret;             // Подготовленный ключ Ed25519 на всё время жизни пула.
    struct secure_channel cache[8];    // Контексты ECDH только этого потока.
    unsigned replace;                 // Следующая ячейка для замещения.
    struct route_task* measurements;    // Текущая операция, NULL у синхронного кодека.
    const uint8_t* seed;              // Только для прямых вызовов кодека вне пула.
};

/* Обработать одно задание на собственном контексте потока, записать status и output. */
void route_crypto_process(struct route_codec* codec, struct route_task* task);

/* Получить все готовые задания в uasync. Нельзя разрушать пул из обработчика. */
typedef void (*route_results_fn)(void* arg, struct route_task* results);

/* Создать 1..64 рабочих потока со снимком ключей instance. При ошибке NULL. */
struct route_workers* route_workers_create(struct UTUN_INSTANCE* inst, unsigned count, route_results_fn done, void* arg);

/* 0 — принято, -2 — ждать результатов, -1 — ошибка. При отказе задание остаётся у вызывающего. */
int route_workers_submit(struct route_workers* pool, struct route_task* task);

/* Сколько готовых результатов ждёт снятия единственным уведомлением uasync. NULL даёт 0. */
unsigned route_workers_ready(struct route_workers* pool);

/* Освободить непринятый output и резерв уведомления после доставки или остановки пула. */
void route_task_clear(struct route_task* task);

/* Остановить потоки и снять уведомление. Владелец освобождает все ещё не возвращённые задания. */
void route_workers_destroy(struct route_workers* pool);
#endif
