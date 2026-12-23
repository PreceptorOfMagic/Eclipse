#include "coop_apps.h"

#include "coop_session.h"
#include "libgamestream/client.h"

#include <string.h>

/** The next byte that counts in a name, or 0 at its end. */
static unsigned char next_significant(const unsigned char **p) {
    const unsigned char *s = *p;
    while (*s != '\0') {
        /* U+2122 (TM), U+00AE (R), U+00A9 (C) */
        if (s[0] == 0xE2 && s[1] == 0x84 && s[2] == 0xA2) {
            s += 3;
            continue;
        }
        if (s[0] == 0xC2 && (s[1] == 0xAE || s[1] == 0xA9)) {
            s += 2;
            continue;
        }
        unsigned char c = *s++;
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char) (c - 'A' + 'a');
        }
        if (c >= 0x80 || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            *p = s;
            return c;
        }
    }
    *p = s;
    return 0;
}

bool coop_app_same_name(const char *a, const char *b) {
    if (a == NULL || b == NULL) {
        return false;
    }
    if (strcmp(a, b) == 0) {
        return true;
    }
    const unsigned char *pa = (const unsigned char *) a, *pb = (const unsigned char *) b;
    bool any = false;
    for (;;) {
        const unsigned char ca = next_significant(&pa), cb = next_significant(&pb);
        if (ca != cb) {
            return false;
        }
        if (ca == 0) {
            return any;
        }
        any = true;
    }
}

bool coop_app_is_pane(const char *name) {
    return name == NULL || name[0] == '\0' || strcmp(name, COOP_SESSION_APP_NAME) == 0;
}

uint32_t coop_app_name_check(const char *name) {
    uint32_t h = 2166136261u;   /* FNV-1a */
    for (const unsigned char *p = (const unsigned char *) (name != NULL ? name : ""); *p != '\0'; ++p) {
        h = (h ^ *p) * 16777619u;
    }
    return h != 0 ? h : 1;
}

int coop_app_resolve(const APP_LIST *apps, const char *name, int preferred_pane_id) {
    if (coop_app_is_pane(name)) {
        return coop_session_resolve_app_id(apps, preferred_pane_id);
    }
    for (const APP_LIST *app = apps; app != NULL; app = app->next) {
        if (app->id > 0 && app->name != NULL && strcmp(app->name, name) == 0) {
            return app->id;
        }
    }
    for (const APP_LIST *app = apps; app != NULL; app = app->next) {
        if (app->id > 0 && coop_app_same_name(app->name, name)) {
            return app->id;
        }
    }
    return 0;
}
