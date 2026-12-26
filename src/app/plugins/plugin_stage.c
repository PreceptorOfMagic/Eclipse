#include "plugin_stage.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "logging.h"
#include "plugin_json.h"

#define PATH_LIMIT 1024
#define BINDING_LIMIT 65536     /* the manager's own limit */

/**
 * What the library of a binding is called: its "library" when it shares another binding's, otherwise its own "id".
 * Only names that stay inside the directory.
 */
static bool binding_library(const char *path, char *id, size_t size) {
    FILE *file = fopen(path, "rb");
    char *text = file != NULL ? malloc(BINDING_LIMIT + 1) : NULL;
    size_t length = 0;
    if (text != NULL) {
        length = fread(text, 1, BINDING_LIMIT + 1, file);
    }
    if (file != NULL) {
        fclose(file);
    }
    const plugin_json_value_t root = {text, length};
    const bool ok = text != NULL && length <= BINDING_LIMIT && plugin_json_valid(text, length) &&
                    (plugin_json_copy(plugin_json_get(root, "library"), id, size) ||
                     plugin_json_copy(plugin_json_get(root, "id"), id, size)) && id[0] != '\0' && id[0] != '.' &&
                    strchr(id, '/') == NULL;
    free(text);
    return ok;
}

static bool copy_file(const char *from, const char *to) {
    char temporary[PATH_LIMIT + 8];
    snprintf(temporary, sizeof(temporary), "%s.new", to);
    FILE *in = fopen(from, "rb"), *out = in != NULL ? fopen(temporary, "wb") : NULL;
    bool ok = out != NULL;
    char buffer[16384];
    size_t n;
    while (ok && (n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        ok = fwrite(buffer, 1, n, out) == n;
    }
    ok = ok && !ferror(in);
    if (in != NULL) {
        fclose(in);
    }
    if (out != NULL && fclose(out) != 0) {
        ok = false;
    }
    /* Read-only and moved into place whole: the manager never sees half a library. */
    ok = ok && chmod(temporary, 0500) == 0 && rename(temporary, to) == 0;
    if (!ok) {
        unlink(temporary);
    }
    return ok;
}

bool plugin_stage(const char *directory, const char *libraries) {
    DIR *dir = opendir(directory);
    if (dir == NULL || chmod(directory, 0700) != 0) {
        commons_log_warn("Plugins", "Cannot use %s: %s", directory, strerror(errno));
        if (dir != NULL) {
            closedir(dir);
        }
        return false;
    }
    bool ok = true;
    const struct dirent *entry;
    while (ok && (entry = readdir(dir)) != NULL) {
        const char *suffix = strrchr(entry->d_name, '.');
        if (suffix == NULL || strcmp(suffix, ".json") != 0) {
            continue;
        }
        char binding[PATH_LIMIT], id[256], from[PATH_LIMIT], to[PATH_LIMIT];
        if ((size_t) snprintf(binding, sizeof(binding), "%s/%s", directory, entry->d_name) >= sizeof(binding) ||
            !binding_library(binding, id, sizeof(id)) ||
            (size_t) snprintf(from, sizeof(from), "%s/lib%s.so", libraries, id) >= sizeof(from) ||
            (size_t) snprintf(to, sizeof(to), "%s/%s.so", directory, id) >= sizeof(to)) {
            commons_log_warn("Plugins", "%s is not a usable binding", entry->d_name);
            ok = false;
            break;
        }
        struct stat source, target;
        if (stat(from, &source) != 0) {
            commons_log_warn("Plugins", "%s has no library in this package (%s)", entry->d_name, from);
            ok = false;
        } else if ((lstat(to, &target) != 0 || !S_ISREG(target.st_mode) || target.st_size != source.st_size) &&
                   !copy_file(from, to)) {
            commons_log_warn("Plugins", "Could not copy %s: %s", from, strerror(errno));
            ok = false;
        }
    }
    closedir(dir);
    return ok;
}
