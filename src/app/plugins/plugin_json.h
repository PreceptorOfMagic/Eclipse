/*
 * The small amount of JSON the plugin host needs: building requests and viewer events, and reading the replies and
 * messages a provider sends. The app has no JSON library on every platform (webOS has pbnjson, the others none).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A growing text buffer. Start from {0}; a failed allocation or a non-finite number sets @c failed for good. */
typedef struct plugin_json_t {
    char *data;
    size_t length, capacity;
    bool failed;
} plugin_json_t;

/** Appends printf-formatted JSON exactly as given. Never pass text from outside through it: use the string call. */
void plugin_json_raw(plugin_json_t *json, const char *fmt, ...)
#if defined(__GNUC__)
__attribute__((format(gnu_printf, 2, 3)))
#endif
;

/** Appends @p text as a quoted, escaped string, or null for NULL. Invalid UTF-8 becomes U+FFFD. */
void plugin_json_string(plugin_json_t *json, const char *text, size_t length);

/** Appends a number with a '.' whatever the locale. */
void plugin_json_number(plugin_json_t *json, double value);

void plugin_json_free(plugin_json_t *json);

/** A borrowed value inside a document. @c text is NULL when absent. */
typedef struct plugin_json_value_t {
    const char *text;
    size_t length;
} plugin_json_value_t;

/** Checks a complete UTF-8 document with nothing but white space after it, at most 32 levels deep. */
bool plugin_json_valid(const char *text, size_t length);

/** The member @p key of an object from a valid document. Escaped keys are not matched. */
plugin_json_value_t plugin_json_get(plugin_json_value_t object, const char *key);

bool plugin_json_is_object(plugin_json_value_t value);

/** False when the value is absent, not a number, or outside [@p min, @p max]. */
bool plugin_json_int(plugin_json_value_t value, int64_t min, int64_t max, int64_t *out);

bool plugin_json_bool(plugin_json_value_t value, bool fallback);

/** Copies an unescaped string. False when it is not one or does not fit. */
bool plugin_json_copy(plugin_json_value_t value, char *out, size_t capacity);

#ifdef __cplusplus
}
#endif
