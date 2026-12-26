#pragma once

typedef struct session_t session_t;

/** The stream thread of a plugin session: the counterpart of session_worker() (src/app/plugins/README.md). */
int session_worker_plugin(session_t *session);
