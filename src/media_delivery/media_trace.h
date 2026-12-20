/* События попытки передачи для media=debug. Одинаковый transfer_id на двух узлах
 * позволяет стенду связать выбор диапазона, выдачу и приём без вывода содержимого. */
#ifndef UTUN_MEDIA_TRACE_H
#define UTUN_MEDIA_TRACE_H
#include "../../lib/chat_timing.h"
#include "../../lib/debug_config.h"
#include "../../lib/u_async.h"

#include "../utun_instance.h"
#include "../routing_layer/topo_group.h"
#include "../routing_layer/topo_node.h"

/* Для журнала после UP. Поле узла не даёт разрешения на передачу. */
static inline const char* md_cm_path(struct UTUN_INSTANCE* inst, uint64_t group, const uint8_t peer[32]) {
    struct TOPO_GROUP* g = inst->topo_groups ? topo_groups_find(inst->topo_groups,group) : NULL;
    struct TOPO_GROUP_NODE* n = g ? topo_node_find_by_ed(g,peer) : NULL;
    switch (n ? n->conn_mgr_type : CONN_TYPE_NONE) {
        case CONN_TYPE_DIRECT: return "direct";
        case CONN_TYPE_REVERSE: return "reverse";
        case CONN_TYPE_INDIRECT: return "indirect";
        default: return "unknown";
    }
}

/* id — UUID запроса, event — имя этапа, fmt — поля key=value. Время BOOTTIME в мкс. */
#define MD_EVENT(id, event, fmt, ...) \
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_EVENT t=%llu id=%s event=" event " " fmt, \
                (unsigned long long)get_time_us(), PROFILE_UUID(id), ##__VA_ARGS__)

/* Развилки поиска, в том числе до создания UUID выдачи. Пары key=value читает media_report.py. */
#define MD_SEARCH(file, block, event, fmt, ...) \
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MD_SEARCH t=%llu file=%s block=%d event=" event " " fmt, \
                (unsigned long long)get_time_us(), PROFILE_UUID(file), (int)(block), ##__VA_ARGS__)
#endif
