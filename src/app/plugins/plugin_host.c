#include "plugin_host.h"

#include <SDL_mutex.h>
#include <string.h>
#include <sys/stat.h>

#include "logging.h"
#include "util/path.h"

#define HOST_ID "eclipse"

static M7PluginManager *manager = NULL;
/* The manager is used by the UI thread (is a plugin there?) and by the session thread (open it). */
static SDL_mutex *manager_lock = NULL;

static const char *last_error(void) {
    const char *error = m7_plugins_error();
    return error != NULL && error[0] != '\0' ? error : "no reason given";
}

bool plugin_host_init(const char *private_data, const char *bundled) {
    if (manager != NULL) {
        return true;
    }
    if (private_data == NULL || bundled == NULL || path_dir_ensure(private_data) != 0) {
        commons_log_warn("Plugins", "No directory for the plugin manager; plugins are off");
        return false;
    }
    struct stat info;
    if (stat(bundled, &info) != 0) {
        commons_log_info("Plugins", "This installation has no plugins (%s)", bundled);
        return false;
    }
    if (manager_lock == NULL) {
        manager_lock = SDL_CreateMutex();
    }
    manager = m7_plugins_create(HOST_ID, APP_VERSION, private_data, bundled);
    if (manager == NULL) {
        commons_log_warn("Plugins", "The plugin manager did not start: %s", last_error());
        return false;
    }
    commons_log_info("Plugins", "Plugin manager ready, plugins from %s", bundled);
    return true;
}

void plugin_host_deinit(void) {
    if (manager == NULL) {
        return;
    }
    SDL_LockMutex(manager_lock);
    m7_plugins_destroy(manager);
    manager = NULL;
    SDL_UnlockMutex(manager_lock);
}

bool plugin_host_has_session_provider(void) {
    if (manager == NULL) {
        return false;
    }
    SDL_LockMutex(manager_lock);
    const int host = m7_plugins_selected(manager, "host-provider/1");
    const int session = m7_plugins_selected(manager, "session-provider/1");
    if (host < 0 || session < 0) {
        commons_log_warn("Plugins", "Could not read the plugin selection: %s", last_error());
    } else if (host != session) {
        commons_log_warn("Plugins", "host-provider and session-provider must be installed together (%d and %d)", host,
                         session);
    }
    SDL_UnlockMutex(manager_lock);
    return host == 1 && session == 1;
}

M7PluginSession *plugin_host_open(const char *contract) {
    if (manager == NULL) {
        return NULL;
    }
    M7OpenV1 open;
    memset(&open, 0, sizeof(open));
    open.size = sizeof(open);
    SDL_LockMutex(manager_lock);
    M7PluginSession *session = m7_plugins_open(manager, contract, &open);
    if (session == NULL) {
        commons_log_error("Plugins", "Could not open %s: %s", contract, last_error());
    }
    SDL_UnlockMutex(manager_lock);
    return session;
}
