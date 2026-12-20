/* Связь владельцев передач с подписчиками chat_media. Только uasync, без синхронных вызовов подписчиков. */
#ifndef UTUN_CHAT_MEDIA_PRIV_H
#define UTUN_CHAT_MEDIA_PRIV_H
#include "chat_media.h"
/* Перечитать состояние после commit. message=NULL для всей беседы, seq только для DM.
 * failure задаёт ошибку запуска или сохранения, которую не удалось отразить в БД. */
void chat_media_changed(struct UTUN_INSTANCE* inst, const char* space, const uint8_t* message, uint64_t seq, enum chat_media_error failure);
/* Удалить подписки перед остановкой чата и отсоединить ещё выполняемые чтения. */
void chat_media_stop(struct UTUN_INSTANCE* inst);
/* Удержать путь завершившегося запроса до первого READ после commit, включая немедленную проверку квоты. */
void chat_media_committed(struct UTUN_INSTANCE* inst, const char* channel, const uint8_t message[32], const char* path);
/* После вытеснения копии из кеша перечитать связанные с ней подписки. */
void chat_media_evicted(struct UTUN_INSTANCE* inst, const char* path);
/* 1, если путь удерживается плеером. */
int chat_media_path_busy(struct UTUN_INSTANCE* inst, const char* path);
/* Запустить ручную загрузку CHAT, сверив постоянный ключ при повторном чтении строки. 0 принято, -1 отказ. */
int chat_media_request_group(struct UTUN_INSTANCE* inst, const char* channel, int64_t id, const uint8_t message[32]);
#endif
