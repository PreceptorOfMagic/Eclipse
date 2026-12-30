#pragma once

#include "../pcmanager.h"
#include "discovery/discovery.h"
#include "executor.h"
#include "uuidstr.h"
#include <SDL.h>

typedef struct app_t app_t;
typedef struct pcmanager_listener_list pcmanager_listener_list;
typedef struct discovery_task_t discovery_task_t;

typedef enum pcmanager_notify_type_t {
    PCMANAGER_NOTIFY_ADDED,
    PCMANAGER_NOTIFY_UPDATED,
    PCMANAGER_NOTIFY_REMOVED,
} pcmanager_notify_type_t;

typedef struct {
    pcmanager_t *manager;
    SERVER_STATE state;
    SERVER_DATA *server;
    uuidstr_t uuid;
} pclist_update_context_t;

struct pcmanager_t {
    app_t *app;
    SDL_threadID thread_id;
    executor_t *executor;
    pclist_t *servers;
    SDL_mutex *lock;
    pcmanager_listener_list *listeners;
    discovery_t discovery;
    /* False when hosts.ini existed but could not be opened or parsed.  In that
     * state an empty in-memory list must not replace the user's recoverable file. */
    bool known_hosts_save_allowed;
};

void serverdata_free(PSERVER_DATA data);

/** @p server, or the same PC asked at its cable's address when it was reached over its Wi-Fi (then @p server is freed). */
PSERVER_DATA serverdata_prefer_cable(GS_CLIENT client, PSERVER_DATA server);

PSERVER_DATA serverdata_new();

PSERVER_DATA serverdata_clone(const SERVER_DATA *src);

void pcmanager_lock(pcmanager_t *manager);

void pcmanager_unlock(pcmanager_t *manager);

void pcmanager_load_known_hosts(pcmanager_t *manager);

void pcmanager_save_known_hosts(pcmanager_t *manager);

void pcmanager_lan_host_discovered(const sockaddr_t *addr, pcmanager_t *manager);
