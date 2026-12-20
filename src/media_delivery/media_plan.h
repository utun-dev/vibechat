/* План одного блока. Все вызовы в потоке ядра. Координатор хранит только
 * рекомендации и последние отчёты, никаких ссылок на файлы и транспорт.
 * md_tree_report принимает снимок, md_tree_build формирует локальные задания.
 * Сроки и now в единицах get_time_tb (0,1 мс). */
#ifndef UTUN_MEDIA_PLAN_H
#define UTUN_MEDIA_PLAN_H
#include "media_delivery_proto.h"

#define MD_TREE_LIMIT 128
#define MD_TREE_STALE 60000ULL
#define MD_TREE_LEASE 20000ULL

/* История одной полосы одного UUID. При паузе, смене эпохи или владельца
 * сбрасывается, поэтому время ожидания данных у предыдущего узла не входит. */
struct md_plan_watch {
    uint64_t sampled, idle, rising;  // Последний срез, начало ожидания ACK и роста отставания.
    unsigned gap, acked, baseline;    // Отставание сейчас, позиция ACK и отставание перед ростом.
    unsigned increases;               // Число последовательных увеличений.
};

/* Обновить срез в единицах 0,1 мс. Позиции в частях. Вернуть 1 и заполнить
 * lag при устойчивом росте или остановке, иначе 0. Метку child задаёт вызывающий. */
int md_plan_observe(struct md_plan_watch* watch, unsigned lane, unsigned ready, unsigned acked,
                    uint64_t now, struct media_plan_lag* lag);

struct md_tree_peer {
    uint8_t key[32];                  // Авторизованный участник группы.
    struct media_plan_status status;   // Фактические входы, позиции и доступность.
    uint64_t updated;                  // Приход последнего статуса по часам координатора, 0,1 мс.
    uint64_t replied;                  // serial последнего подтверждённого снимка по часам получателя, мкс.
    uint64_t until[MEDIA_LANES];       // Срок неподтверждённой рекомендации.
    uint8_t assigned[MEDIA_LANES];     // Индекс + 1. До первого отчёта держим место в плане.
    uint8_t actual[MEDIA_LANES];       // Индекс + 1 из последнего снимка.
    uint8_t rejected[MEDIA_LANES];     // Кандидат, у которого не удалось начать приём.
    uint64_t retry[MEDIA_LANES];       // Когда допустимо снова предложить этого поставщика.
    uint8_t load[MEDIA_LANES];         // Входящие запросы к этому поставщику по полосам.
    unsigned clients, pending;         // Все пары узлов и ещё не учтённые в снимке.
    uint8_t slow;                      // Полосы, по которым текущий поставщик сообщил об отставании.
    struct media_pkt_plan out;         // Для отправки только новые назначения этого прохода.
};

struct md_tree {
    struct md_tree* next;
    struct media_plan_key key;
    uint64_t group, generation, touched;
    unsigned count, turn, dirty; // Пересчёт только после нового снимка.
    uint64_t seed_after[MEDIA_LANES]; // Срок первого CHECK или последнего предложения обратиться к автору.
    unsigned seed_next[MEDIA_LANES];  // С кого продолжать обход, если у предыдущего резерв не появился.
    struct md_tree_peer peers[MD_TREE_LIMIT];
};

/* Стабильный порядок кандидатов для вложения. Вернёт 1, если key
 * предпочтительнее best или best равен NULL. Список обходится в любом порядке. */
int md_plan_prefer(const uint8_t media[16], const uint8_t key[32], const uint8_t* best);

/* Включить или обновить узел. Вернуть 1 при изменении, 0 для устаревшего
 * отчёта, -1 при превышении лимита. Снимок уже проверен вызывающим. */
int md_tree_report(struct md_tree* tree, const uint8_t peer[32], const struct media_plan_status* status, uint64_t now);
/* Назначить новые связи. Существующие остаются до смены, подтверждения или истечения срока. */
void md_tree_build(struct md_tree* tree, uint64_t now);
#endif
