/* Стендовая модель одного пути UDP. Для каждого линка нужна своя нулевая структура.
 * Вызывать four_state_ack на каждом точном ACK. Откат по таймеру выполняет bbr_udp_probe_expire. */
#pragma once
#include "etcp_bbr.h"

struct four_state {
    struct bbr_rx_point first;    // Начало интервала в часах приёмника.
    uint64_t probe_deadline;      // Срок текущей пробы, TB. По нему отбрасываем старые ACK после таймера.
    uint64_t after_tb;            // Принимаем замеры только от DATA, отправленных после изменения темпа.
    uint64_t loaded, acked;       // Подтверждённые байты линии при наличии спроса и всего.
    uint32_t previous, delay;     // Минимумы прямой добавки за прошлый и текущий интервал, мкс.
    uint32_t rtt;                 // Минимум RTT за интервал, мкс. Определяет запас на оборот ACK.
    uint32_t noise;               // Шум для оценки роста, мкс.
};

// u и b относятся к одному линку, s — измерения ACK, cwnd и pace — вход/выход в байтах DATA и Б/с линии.
// mss — размер DATA, flight — занятые байты после ACK, limited — упирались ли в окно до ACK.
void four_state_ack(struct four_state* u, struct bbr* b, const struct bbr_rate_sample* s, uint32_t* cwnd, uint32_t* pace,
                    uint32_t mss, uint32_t flight, int limited);
