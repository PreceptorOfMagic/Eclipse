/*
 * The streaming SDK's plugin manager inside Eclipse (Nonary/Streaming-SDK, plugins/capi). One manager for the
 * program; the platform says where its private data and the plugins shipped with the app are. See README.md.
 */
#pragma once

#include <stdbool.h>

#include "plugin_manager.h"
#include "stream_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Creates the manager. Both directories must be absolute; they are created if missing.
 *
 * @p private_data: the manager's settings, writable by this app only.
 * @p bundled: the plugins that come with the app (<slot>.json and <id>.so side by side). The manager runs what it
 * finds there with the app's own rights, so nothing but the app's installation may write to it.
 * Returns false, with the reason in the log, when plugins are not available. The app then works without them.
 */
bool plugin_host_init(const char *private_data, const char *bundled);

/** Also unloads nothing that a session still uses: sessions keep their own libraries. */
void plugin_host_deinit(void);

/** The host-provider/1 and session-provider/1 pair is installed and switched on. Runs no plugin code. */
bool plugin_host_has_session_provider(void);

/** Opens one contract on the calling thread, which must also close it. NULL with the reason in the log. */
M7PluginSession *plugin_host_open(const char *contract);

#ifdef __cplusplus
}
#endif
