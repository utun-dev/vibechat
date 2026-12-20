/* Перенос исходных подписей проигравшего хвоста. Все операции выполняет SQL-owner
 * журнала внутри WRITE. Очередь хранит ссылки на архив, допуск меняет только журнал. */
#ifndef UTUN_ADMIN_REPLAY_H
#define UTUN_ADMIN_REPLAY_H
#include "admin_log.h"

/* Собрать кандидатов из текущей ранее проверенной ветки до отката после boundary. */
int admin_replay_capture(sqlite3* db, const uint8_t group[32], uint64_t boundary);

/* Сохранить точный оригинал, вложенный в перенос. Уже сохранённые байты должны совпадать. */
int admin_replay_archive(sqlite3* db, const struct admin_log_record* original, const struct admin_log_frame* frame);

/* Раскрыть подписанный оригинал из поля record. При отсутствии поля возвращает пустой frame.
 * Полученный буфер освобождает caller через u_free, original заимствует его содержимое. */
int admin_transfer_decode(sqlite3* db, const struct admin_log_record* row, struct admin_log_frame* frame, struct admin_log_record* original);

/* Добавить к сохранённой голове одну запись с точными байтами оригинала. */
int admin_replay_transfer(sqlite3* db, const struct admin_log_record* original, const struct admin_log_frame* frame,
    const uint8_t signer[32], const uint8_t seed[32], uint64_t timestamp, int* changed);

/* Извлечь и проверить подписанные личные блоки. Вернуть первую недействительную позицию. */
int admin_state_proof_cut(sqlite3* db, const struct admin_log_record* record, uint64_t* invalid_from);
#endif
