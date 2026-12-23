/*
 * WHICH APP EACH PC OPENS IN A CO-OP SESSION.
 *
 * App ids belong to the host that issued them, so a choice is kept as a NAME and turned into an id
 * against each PC's own list at every launch. An empty name is the default: Umbra's "Co-op Pane"
 * (a desktop the players start a game from), found by its exact name as before.
 *
 * The same game is often spelled a little differently on two PCs ("Halo(TM): Reach" / "Halo Reach"),
 * so real apps are compared by letters and digits only, without case. Bytes outside ASCII are kept
 * as they are -- a Japanese title must not compare equal to every other one -- except the trademark
 * signs, which launchers add or leave out.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct APP_LIST;

#define COOP_APP_NAME_MAX 128

/** True when both names are the same app by the rule above. Two names with nothing left to compare
 *  are the same only when they are identical. */
bool coop_app_same_name(const char *a, const char *b);

/** Is this the default choice: NULL, empty, or the pane's own name? */
bool coop_app_is_pane(const char *name);

/** A name as a number, to hand to the second process: the environment does not carry every byte of a UTF-8
 *  name unchanged on Windows. Never 0. */
uint32_t coop_app_name_check(const char *name);

/** The id for @p name in one host's list, 0 when it is not there. An identical name wins over one that
 *  is only the same by coop_app_same_name(). The default choice resolves to the Co-op Pane, preferring
 *  @p preferred_pane_id as coop_session_resolve_app_id() does. */
int coop_app_resolve(const struct APP_LIST *apps, const char *name, int preferred_pane_id);

#ifdef __cplusplus
}
#endif
