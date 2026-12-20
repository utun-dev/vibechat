/* Общий транспорт MP3 и видеопульта. Объявление подписано и рассылается в CHAT-группе; команды и звук идут по разным очередям router.
 * Все вызовы только в uasync. Доставка в GUI через CHAT_EVT_MP3_PLAYER либо CHAT_EVT_VIDEO_REMOTE. Пульт доступен лишь в своей группе устройств. */
#ifndef CHAT_MP3_H
#define CHAT_MP3_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct UTUN_INSTANCE;
struct TOPO_GROUP;

enum chat_mp3_lane { CHAT_MP3_PRESENCE = 0, CHAT_MP3_CONTROL, CHAT_MP3_AUDIO, CHAT_MP3_REMOTE, CHAT_VIDEO_REMOTE };
#define CHAT_MP3_EVENT_SIZE 73       /* Смещение payload: lane, 32+32 ключи группы и пира, 8 мкс BE. */
#define CHAT_MP3_MAX_PAYLOAD 1600    /* Один ограниченный router dgram. */

/* Установить/снять bindings сервиса. Destroy допустим после частичного старта. 0 — успех, -1 — ошибка. */
int chat_mp3_init(struct UTUN_INSTANCE* inst);
void chat_mp3_destroy(struct UTUN_INSTANCE* inst);

/* Подписка живёт до уничтожения группы. 0 — успех, -1 — ошибка. */
int chat_mp3_group_init(struct TOPO_GROUP* group);

/* Рассылка номера сессии открытого плеера. group — wire Ed25519, session ненулевой. 0/-1. */
int chat_mp3_announce(struct UTUN_INSTANCE* inst, const uint8_t group[32], uint64_t session);

/* Уведомить о доступности видеопульта связанные устройства данной CHAT-группы.
 * Каждому получателю отправляется отдельный защищённый пакет, возвращает число принятых к отправке. */
int chat_video_notify(struct UTUN_INSTANCE* inst, const uint8_t group[32], const uint8_t* payload, size_t size);

/* Передать payload (копируется) участнику. Для VIDEO_REMOTE группа ролика обязательна. Для MP3_REMOTE группа определяется по лучшему общему пути, group=NULL.
 * 1 — принято transport, 0 — backpressure/нет пути (можно повторить), -1 — неверные аргументы/отказ допуска. */
int chat_mp3_send(struct UTUN_INSTANCE* inst, enum chat_mp3_lane lane, const uint8_t group[32], const uint8_t peer[32],
                  const uint8_t* payload, size_t size);

#ifdef __cplusplus
}
#endif
#endif
