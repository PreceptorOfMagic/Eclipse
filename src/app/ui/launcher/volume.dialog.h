#pragma once

#include "lvgl.h"
#include "uuidstr.h"

/**
 * One PC's volumes while it streams: the PC's own, and one for each program in its volume mixer. Umbra sets them
 * when a stream from here starts and puts the old ones back when it ends (backend/types.h stream_volume_t).
 *
 * Opened from Settings -> Host and from the PC's own menu; a plain msgbox for the same reason as the sign-in
 * editor (pin.dialog.h). Changes are saved when it closes.
 *
 * @param on_closed called when the dialog is gone. May be NULL.
 */
void volume_dialog_open(const uuidstr_t *uuid, void (*on_closed)(void *), void *userdata);

/** "Not changed", "PC 100%", "2 programs", "PC 100%, 2 programs" -- for the row that opens the dialog. */
void volume_summary(const uuidstr_t *uuid, char *out, size_t out_size);
