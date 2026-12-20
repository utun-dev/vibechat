/* Локальная диагностика приёмника. Ядро пишет байты RX, исходы потерь ETCP и отметки полных кадров.
 * Окно читает их по своим курсорам. Сетевой протокол и выдачу media не меняет. */
#ifndef STREAM_FRAME_METER_H
#define STREAM_FRAME_METER_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

struct stream_frame_meter;
enum stream_frame_kind { STREAM_FRAME_DELTA, STREAM_FRAME_KEY, STREAM_FRAME_STRIPE_KEY };
/* Классификация полного кадра по маске KEY. total — число кодированных полос (1..4), для целого кадра тоже 1. */
static inline enum stream_frame_kind stream_frame_kind_from_keys(unsigned keys, unsigned total) {
    return keys == (1u << total) - 1 ? STREAM_FRAME_KEY : keys ? STREAM_FRAME_STRIPE_KEY : STREAM_FRAME_DELTA;
}
struct stream_frame_mark {
    uint64_t at, pts, id; /* Монотонные мкс, PTS источника, ID кадра. ID=0 обозначает разрыв. */
    uint32_t generation; /* Непрерывный участок индекса. */
    enum stream_frame_kind kind; /* KEY всего кадра, отдельных полос или обычный кадр. */
};
struct stream_frame_loss {
    uint64_t previous, at; /* Границы интервала на монотонной шкале (мкс). previous=0 — нет предыдущего замера. */
    uint64_t repaired, unrepaired; /* Прирост счётчиков DATA, в пакетах, не в байтах. */
    unsigned measured, connections; /* Соединения с двумя замерами и всего соединений поставщиков. */
};

/* Создать со ссылкой ядра. NULL при ошибке. Retain/release допустимы из любых потоков. */
struct stream_frame_meter *stream_frame_meter_create(void);
struct stream_frame_meter *stream_frame_meter_retain(struct stream_frame_meter *m);
void stream_frame_meter_release(struct stream_frame_meter *m);

/* Только поток ядра. NULL и отсутствие внешних читателей — no-op. */
void stream_frame_meter_rx(struct stream_frame_meter *m, size_t bytes);
void stream_frame_meter_mark(struct stream_frame_meter *m, uint64_t pts, uint64_t id, uint32_t generation, enum stream_frame_kind kind);

/* Потокобезопасный накопительный RX и позиция кольца для нового читателя. */
uint64_t stream_frame_meter_bytes(const struct stream_frame_meter *m);
uint64_t stream_frame_meter_tail(const struct stream_frame_meter *m);

/* Копирует до capacity новых отметок с at<=until и сдвигает cursor. При вытеснении прибавляет число потерянных.
 * Если автор занят, ничего не меняет и возвращает 0. */
size_t stream_frame_meter_read(struct stream_frame_meter *m, uint64_t *cursor, uint64_t until, struct stream_frame_mark *out,
                               size_t capacity, uint64_t *lost);

/* Только поток ядра. Begin возвращает 1 при активных читателях. После него передать снимки соединений
 * по их lifetime ID и вызвать end. Соединения, которых не было в предыдущем замере, только задают базу. */
int stream_frame_meter_loss_begin(struct stream_frame_meter *m, uint64_t at);
void stream_frame_meter_loss_observe(struct stream_frame_meter *m, uint64_t id, uint64_t repaired, uint64_t unrepaired);
void stream_frame_meter_loss_end(struct stream_frame_meter *m);

/* Позиция для нового читателя и неблокирующее чтение интервалов, аналогично кольцу полных кадров. */
uint64_t stream_frame_meter_loss_tail(const struct stream_frame_meter *m);

size_t stream_frame_meter_loss_read(struct stream_frame_meter *m, uint64_t *cursor, uint64_t until, struct stream_frame_loss *out,
                                    size_t capacity, uint64_t *lost);
#ifdef __cplusplus
}
#endif
#endif
