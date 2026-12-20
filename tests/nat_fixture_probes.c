/* Изоляция тестов определения NAT. После NODEINFO фоновая проверка маршрутов может послать
 * PING от помощника ещё до старта опыта. Ответ владельца займёт единственный свежий IP.
 * Явные PING, все запросы детектора и учёт контактов остаются настоящими.
 * Сами пробы маршрутов отдельно проверяет test_route_connectivity. */
#include "debug_config.h"
#include "routing_layer/route_connectivity.h"

void __wrap_route_connectivity_probe_node(struct UTUN_INSTANCE *instance, struct TOPO_GROUP *group, struct TOPO_GROUP_NODE *node) {
    (void)instance;
    (void)group;
    DEBUG_DEBUG(DEBUG_CATEGORY_NAT, "NAT fixture skips background route probe to node=%016llx",
        (unsigned long long)node->node_id);
}
