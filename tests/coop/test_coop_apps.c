/* Co-op app choice: names compared across two PCs, and resolved to each PC's own id. */
#include "coop_apps.h"
#include "coop_session.h"
#include "libgamestream/client.h"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The pane's own resolver has its test elsewhere; here only that the default choice reaches it. */
int coop_session_resolve_app_id(const APP_LIST *apps, int preferred_id) {
    (void) preferred_id;
    for (const APP_LIST *a = apps; a != NULL; a = a->next) {
        if (strcmp(a->name, COOP_SESSION_APP_NAME) == 0) { return a->id; }
    }
    return 0;
}

int main(void) {
    assert(coop_app_same_name("Halo\xE2\x84\xA2: Reach", "halo reach"));
    assert(coop_app_same_name("Tom Clancy's The Division\xC2\xAE 2", "Tom Clancys The Division 2"));
    assert(!coop_app_same_name("Portal", "Portal 2"));
    assert(!coop_app_same_name("Portal 2", "Portal"));
    assert(!coop_app_same_name("\xE3\x82\xBC", "\xE3\x83\xAB"));   /* two Japanese titles */
    assert(!coop_app_same_name("!!!", "???"));
    assert(coop_app_same_name("!!!", "!!!"));
    assert(!coop_app_same_name(NULL, "a") && !coop_app_same_name("a", ""));

    APP_LIST pane = {.name = (char *) COOP_SESSION_APP_NAME, .id = 9};
    APP_LIST exact = {.name = (char *) "Halo Reach", .id = 7, .next = &pane};
    APP_LIST loose = {.name = (char *) "HALO: Reach", .id = 5, .next = &exact};
    assert(coop_app_resolve(&loose, "Halo Reach", 0) == 7);   /* identical beats similar */
    assert(coop_app_resolve(&loose, "halo reach", 0) == 5);
    assert(coop_app_resolve(&loose, "Doom", 0) == 0);
    assert(coop_app_resolve(&loose, "", 0) == 9 && coop_app_resolve(&loose, NULL, 0) == 9);
    assert(coop_app_resolve(&loose, COOP_SESSION_APP_NAME, 0) == 9);
    assert(coop_app_resolve(NULL, "Halo Reach", 0) == 0);
    assert(coop_app_name_check("Halo") != coop_app_name_check("Halo 2"));
    assert(coop_app_name_check("Halo") == coop_app_name_check("Halo") && coop_app_name_check(NULL) != 0);
    puts("coop_apps: ok");
    return 0;
}
