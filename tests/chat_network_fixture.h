/* Сетевые тесты чата. Задайте ua перед create_node, после utun_instance_destroy и остановки цикла вызовите cleanup_nodes. */
#pragma once
#include "test_membership.h"
#include "utun_instance.h"
#include "chat/chat_core.h"
#include "chat/chat_event.h"
#include "chat/chat_poll.h"
#include "chat/chat_feedback.h"
#include "chat/chat_log.h"
#include "chat/group_policy.h"
#include "chat/member_sync.h"
#include "chat/merkle_sync.h"
#include "chat/db_sync.h"
#include "group/admin_state.h"
#include "routing_layer/topo_group.h"
#include "routing_layer/topo_node_sqlite.h"
#include "transport_layer/node_conn_direct.h"
#include "transport_layer/etcp_connections.h"
#include "transport_layer/etcp.h"
#include "../lib/platform_compat.h"
#include "../lib/socket_compat.h"
#include "../lib/debug_config.h"
#include "../lib/file_io.h"
#include "test_net.h"
#include "test_utils.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static struct UASYNC* ua;
static struct UTUN_INSTANCE* nodes[4];
static char channel[65];
static struct {
    char directory[512]; /* Вмещает MAX_PATH на Windows. */
    char config[1024];   /* Для повторного запуска того же узла с SQL worker. */
} node_files[4];

static void hex(const uint8_t* data, size_t len, char* out) {
    for (size_t i = 0; i < len; i++) snprintf(out + i * 2, 3, "%02x", data[i]);
}

/* Создать узел с отдельной базой. UDP-порт выбирает ОС. */
static struct UTUN_INSTANCE* create_node(unsigned index) {
    assert(index < 4 && !node_files[index].directory[0]);
    char* directory = node_files[index].directory;
    strcpy(directory, "/tmp/utun-chat-network-XXXXXX");
    assert(!test_mkdtemp(directory));
    /* В длинном тесте успевает запуститься штатная проверка каталога медиа. */
    char media[544];
    snprintf(media, sizeof(media), "%s/media/", directory);
    assert(!file_io_mkdir_parents(media, 0700));
    uint8_t device_x[32], device_seed[32];
    assert(sc_identity_generate_config(device_x, device_seed) == SC_OK);
    char private_key[65], public_key[65];
    hex(device_seed, 32, private_key);
    hex(device_x, 32, public_key);
    snprintf(node_files[index].config, sizeof(node_files[index].config),
        "[global]\ndb_path=%s\nmy_private_key=%s\nmy_public_key=%s\nkeepalive_adaptive=0\n"
        "[server: udp]\naddr=127.0.0.1:0\ntype=public\n[allowed_keys]\nallow_all=1\n"
        "[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\n", directory, private_key, public_key);
    struct UTUN_INSTANCE* inst = utun_instance_create_from_str(ua, node_files[index].config);
    assert(inst && !utun_core_start(inst) && !chat_service_start(inst));
    return inst;
}

/* При запуске через runner временные каталоги нужны ему для сбора логов. */
static void cleanup_nodes(void) {
    const char* registry = getenv("UTUN_TEST_TEMP_REGISTRY");
    if (registry && *registry) return;
    for (unsigned i = 0; i < 4; i++) {
        if (node_files[i].directory[0]) assert(!test_remove_tree(node_files[i].directory));
    }
}
