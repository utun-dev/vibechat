/* Вложения истории CHAT и DM. Вызывать в uasync. Для разового результата — get/find_adjacent/download,
 * для наблюдения до unsubscribe — subscribe. SQLite и раскрытие DM-метаданных выполняет DB worker.
 * Вызовы с listener копируют аргументы. 0 — принято, -1 — отказ без callback. */
#ifndef UTUN_CHAT_MEDIA_H
#define UTUN_CHAT_MEDIA_H
#include "../media_async/attachment.h"
#ifdef __cplusplus
extern "C" {
#endif
struct UTUN_INSTANCE;
struct chat_media_ref {
    char space[65]; /* CHAT — hex Ed25519 группы, DM — десятичный conv_id. */
    uint8_t message[32]; /* CHAT — message_id, DM — Ed25519 автора. */
    uint64_t generation, seq; /* Только DM, оба обязательны. Для CHAT оба нулевые. */
};
enum chat_media_state {
    CHAT_MEDIA_IDLE, CHAT_MEDIA_QUEUED, CHAT_MEDIA_WAIT_SOURCE, CHAT_MEDIA_DOWNLOADING,
    CHAT_MEDIA_VERIFYING, CHAT_MEDIA_WAIT_KEY, CHAT_MEDIA_DECRYPTING, CHAT_MEDIA_READY,
    CHAT_MEDIA_FAILED, CHAT_MEDIA_UNAVAILABLE
};
enum chat_media_error {
    CHAT_MEDIA_OK, CHAT_MEDIA_END, CHAT_MEDIA_MISSING, CHAT_MEDIA_DENIED, CHAT_MEDIA_ARCHIVED,
    CHAT_MEDIA_DATABASE, CHAT_MEDIA_TRANSFER, CHAT_MEDIA_INVALID, CHAT_MEDIA_STOPPED
};
struct chat_media_snapshot {
    struct chat_media_ref ref; /* Найденное сообщение, при отсутствии — исходное. */
    enum chat_media_state state; /* Только READY разрешает открывать path. */
    enum chat_media_error error; /* END — граница истории в выбранном направлении. */
    struct attachment_info info; /* Доступные метаданные, kind=0 до раскрытия шифротекста. */
    char mime[96], path[1024]; /* MIME и полный путь к проверенной локальной копии. */
    uint8_t author[32], object[16]; /* Автор и идентификатор передачи. */
    uint64_t timestamp; /* Время сообщения в исходных единицах истории. */
    uint64_t size; /* Размер файла без шифрования, 0 до появления метаданных или для пустого файла. */
    uint64_t received, total; /* Байты передачи, включая шифрование. */
};
struct chat_media_listener {
    uint64_t id; /* Ненулевой ID запроса в пределах callback и arg. */
    void (*callback)(void* arg, uint64_t id, const struct chat_media_snapshot* value); /* value заимствован до возврата. */
    void* arg; /* Контекст клиента. В callback разрешено отписываться. */
};
enum chat_media_flags {
    CHAT_MEDIA_FETCH = 1, /* При подписке один раз запросить файл или повысить приоритет. */
    CHAT_MEDIA_PIN = 2 /* Не вытеснять просматриваемый файл из кеша CHAT до отписки. */
};
/* Стабильные строки состояний и причин для логов и headless API. */
const char* chat_media_state_name(enum chat_media_state state);
const char* chat_media_error_name(enum chat_media_error error);
/* Снимок без запуска передачи. */
int chat_media_get(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, struct chat_media_listener listener);
/* Ближайшее вложение в видимой истории, kind=0 для любого, direction=-1 назад или +1 вперёд. */
int chat_media_find_adjacent(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, enum attachment_kind kind,
                             int direction, struct chat_media_listener listener);
/* Начальный снимок и изменения. flags — комбинация chat_media_flags или 0. */
int chat_media_subscribe(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, unsigned flags, struct chat_media_listener listener);
/* Ручная загрузка, повышение приоритета или повтор после ошибки. Возвращает снимок постановки, готовность отслеживает subscribe. */
int chat_media_download(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref, struct chat_media_listener listener);
/* Снять ожидание, включая незавершённый одноразовый запрос. Сама загрузка продолжится. */
void chat_media_unsubscribe(struct UTUN_INSTANCE* inst, struct chat_media_listener listener);
/* После успешного открытия DM отправить TAKEN, для CHAT ничего не делать. 0 принято, -1 отказ. */
int chat_media_opened(struct UTUN_INSTANCE* inst, const struct chat_media_ref* ref);
#ifdef __cplusplus
}
#endif
#endif
