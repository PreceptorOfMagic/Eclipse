/*
 * Viewer events for a session provider: what the app would have sent on its own GameStream connection, as the JSON
 * reports of the SDK's runtime/stream-providers.md. The input threads add, the session thread takes.
 *
 * The queue is bounded and, as in the SDK's own viewer, a full one fails the session: silently losing a report could
 * leave a key or a stick held on the host. Two kinds of report that only ever carry "where it is now" (a pad's sticks
 * with unchanged buttons, and relative pointer motion) replace or extend the newest report instead of piling up.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "stream/stream_link.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The calls that take the place of moonlight-common-c's while a plugin session runs (stream/stream_link.h). */
extern const stream_link_ops_t plugin_input_ops;

/** Empties the queue and accepts reports. @p contacts: the provider takes touch reports (its negotiation reply). */
void plugin_input_open(bool contacts);

/** Refuses further reports. What is queued can still be taken, so releases reach the provider before it stops. */
void plugin_input_close(void);

/** The oldest report, owned by the caller (free()), or NULL. */
char *plugin_input_take(size_t *length);

/** A report did not fit or could not be built: the session must end. */
bool plugin_input_failed(void);

/** The controller that was used last, for a pulse that names none. */
int plugin_input_last_pad(void);

/** Pictures accepted so far, the SDK's "presented" report. */
void plugin_input_presented(unsigned count);

/** Mastering metadata from the provider for stream_get_hdr_metadata(); NULL when it gave none. */
void plugin_input_set_hdr_metadata(const SS_HDR_METADATA *metadata);

/** The provider's own measurement of the network, for stream_get_rtt(). Zero until it reports one. */
void plugin_input_set_rtt(uint32_t rtt, uint32_t variance);

#ifdef __cplusplus
}
#endif
