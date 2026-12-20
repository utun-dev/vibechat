/* Локальный бюджет транспортного RS для одного исходящего соседа STREAM.
 * Вызов раз в 100 мс с накопительными счётчиками. Нет таймеров, ссылок на соединение и потоков.
 * Состояние изначально нулевое. Обнулить вместе с выходом из Low Latency или сменой соединения. */
#ifndef STREAM_RS_BUDGET_H
#define STREAM_RS_BUDGET_H

#include <stdint.h>
#include "../transport_layer/etcp_rs.h"

struct stream_rs_sample {
    struct etcp_rs_snapshot tx; // Фактические отправки на этом соединении и обе очереди ETCP.
    uint64_t now_ms, revision; // Монотонные часы и состав выдач.
    uint64_t pending, oldest_ms; // Невыпущенные блоки активных Low Latency выдач и их максимальный возраст.
    uint64_t sent, removed; // Переданные ETCP низколатентные байты и списания очереди STREAM за время жизни пира.
    int blocked; // Есть живые данные, ожидающие именно допуска в транспорт.
};

enum stream_rs_decision {
    STREAM_RS_KEEP, STREAM_RS_REDUCE, STREAM_RS_PROBE, STREAM_RS_ROLLBACK, STREAM_RS_RELEASE
};

struct stream_rs_budget {
    struct stream_rs_sample samples[6]; // Два соседних окна по три замера, старые первыми.
    unsigned count;
    struct etcp_rs_budget limit, stable; // Действующий предел и предел до первой неподтверждённой пробы.
    uint64_t clear_ms, probe_ms, before_Bps; // Начало спокойной подачи, начало пробы и предшествующая цена защиты.
    unsigned hold_ms; // После неудачного повышения выдержка растёт с 2 до 4 и 8 секунд.
    uint64_t wait_ms, growth_Bps; // Время ожидания в очереди и её рост в байтах DATA/с.
    uint64_t fresh_Bps, parity_Bps; // Расход линии на первые передачи и проверочные пакеты, Б/с.
    uint32_t forward_growth_us; // Подтверждённое увеличение задержки на одном пути за два последних интервала.
};

/* Обновить состояние b по снимку s. При решении кроме KEEP передать b->limit транспорту.
 * Все данные передаются по значению или копируются, указатели обязательны. */
enum stream_rs_decision stream_rs_budget_update(struct stream_rs_budget *b, const struct stream_rs_sample *s);

#endif
