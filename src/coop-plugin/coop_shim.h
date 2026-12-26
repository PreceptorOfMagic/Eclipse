/*
 * What Eclipse's co-op code sees where the application used to be.
 *
 * The provider links Eclipse's own streaming sources unchanged. They talk to three things a plugin does not own: the
 * SS4S player, the UI event bus and the application's controllers. coop_shim.c defines those symbols, so the archive
 * members holding the real ones are never pulled in, and turns them into queues the SDK session thread drains.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "stream_provider.h"

typedef struct app_t app_t;

/** Per session: empty queues, forget requests. */
void coop_shim_reset(app_t *app, uint16_t pad_mask);

/** The application keeps a log of this run: fetch the hosts' side of the story into it when the stream ends. */
void coop_shim_keep_logs(bool kept);

/** Free the queues' memory. No Eclipse thread may be running. */
void coop_shim_release(void);

/** Tell the host application something (rumble, HDR, a notice): one JSON object, delivered by coop_shim_drain(). */
void coop_shim_report(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** Has a picture with both PCs in it gone out? None goes out before. */
bool coop_shim_joined(void);

/** The viewer's decoder lost its place: the next composed picture asks both hosts for a fresh one. */
void coop_shim_need_keyframe(void);

/**
 * On the session thread: wait up to @p wait_us for something to deliver, then run posted actions and hand pictures,
 * sound and reports to @p io. Returns true when more is already waiting.
 */
bool coop_shim_drain(const M7StreamIoV1 *io, uint64_t wait_us);
