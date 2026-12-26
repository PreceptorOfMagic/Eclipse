/*
 * The few JSON reads the co-op provider needs, over a borrowed UTF-8 span.
 *
 * The SDK hands every request and input event over as one JSON object. The TV's own parser (pbnjson) exists only on
 * webOS and allocates per value; input events arrive at pad rate. Nothing is copied or allocated here: a value is a
 * span of the caller's text. Malformed or truncated input reads as "absent", never as a wrong value.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *at;     /**< first character of the value; NULL = absent */
    size_t len;
} coop_json_t;

/** The whole document as a value (leading and trailing space removed); absent unless it is exactly one valid value. */
coop_json_t coop_json_parse(const void *text, size_t len);

/** A member of an object; absent when @p object is not an object or has no such key. */
coop_json_t coop_json_get(coop_json_t object, const char *key);

/** Element @p index of an array; absent past its end. */
coop_json_t coop_json_at(coop_json_t array, size_t index);

/** Absent, or the literal null. */
bool coop_json_null(coop_json_t value);

/** Numbers and booleans, with a fallback for anything else. */
double coop_json_num(coop_json_t value, double fallback);
bool coop_json_bool(coop_json_t value, bool fallback);

/** Copy a string value, unescaped. False (and an empty @p out) when it is not a string or does not fit. */
bool coop_json_str(coop_json_t value, char *out, size_t cap);

/** Write @p text as a quoted JSON string. False when it does not fit. */
bool coop_json_quote(const char *text, char *out, size_t cap);
