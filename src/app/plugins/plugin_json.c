#include "plugin_json.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 32

/* ---- writing ---- */

static bool reserve(plugin_json_t *json, size_t more) {
    if (json->failed) {
        return false;
    }
    if (json->length + more + 1 > json->capacity) {
        size_t capacity = json->capacity ? json->capacity : 256;
        while (capacity < json->length + more + 1) {
            capacity *= 2;
        }
        char *grown = realloc(json->data, capacity);
        if (grown == NULL) {
            json->failed = true;
            return false;
        }
        json->data = grown;
        json->capacity = capacity;
    }
    return true;
}

static void append(plugin_json_t *json, const char *bytes, size_t length) {
    if (reserve(json, length)) {
        memcpy(json->data + json->length, bytes, length);
        json->length += length;
        json->data[json->length] = '\0';
    }
}

void plugin_json_raw(plugin_json_t *json, const char *fmt, ...) {
    va_list args, again;
    va_start(args, fmt);
    va_copy(again, args);
    const int needed = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (needed < 0) {
        json->failed = true;
    } else if (reserve(json, (size_t) needed)) {
        vsnprintf(json->data + json->length, (size_t) needed + 1, fmt, again);
        json->length += (size_t) needed;
    }
    va_end(again);
}

/** Length of the well-formed UTF-8 sequence at @p s, 0 if there is none. */
static size_t utf8_sequence(const unsigned char *s, size_t left) {
    if (s[0] < 0x80) {
        return 1;
    }
    const size_t n = s[0] >= 0xC2 && s[0] <= 0xDF ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : s[0] >= 0xF0 && s[0] <= 0xF4 ? 4 : 0;
    if (n == 0 || n > left) {
        return 0;
    }
    for (size_t i = 1; i < n; ++i) {
        if ((s[i] & 0xC0) != 0x80) {
            return 0;
        }
    }
    if ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] > 0x9F) || (s[0] == 0xF0 && s[1] < 0x90) ||
        (s[0] == 0xF4 && s[1] > 0x8F)) {
        return 0;
    }
    return n;
}

void plugin_json_string(plugin_json_t *json, const char *text, size_t length) {
    if (text == NULL) {
        append(json, "null", 4);
        return;
    }
    append(json, "\"", 1);
    for (size_t i = 0; i < length;) {
        const unsigned char c = (unsigned char) text[i];
        const size_t n = utf8_sequence((const unsigned char *) text + i, length - i);
        if (n == 0) {
            append(json, "\xEF\xBF\xBD", 3);
            i++;
        } else {
            if (c == '"' || c == '\\') {
                const char escaped[2] = {'\\', (char) c};
                append(json, escaped, 2);
            } else if (c < 0x20) {
                plugin_json_raw(json, "\\u%04x", c);
            } else {
                append(json, text + i, n);
            }
            i += n;
        }
    }
    append(json, "\"", 1);
}

void plugin_json_number(plugin_json_t *json, double value) {
    if (!isfinite(value)) {
        json->failed = true;
        return;
    }
    char text[40];
    snprintf(text, sizeof(text), "%.9g", value);
    for (char *p = text; *p != '\0'; ++p) {
        if (*p == ',') {
            *p = '.';
        }
    }
    append(json, text, strlen(text));
}

void plugin_json_free(plugin_json_t *json) {
    free(json->data);
    memset(json, 0, sizeof(*json));
}

/* ---- reading ---- */

typedef struct {
    const char *at, *end;
} cursor_t;

static void skip_space(cursor_t *c) {
    while (c->at < c->end && (*c->at == ' ' || *c->at == '\t' || *c->at == '\n' || *c->at == '\r')) {
        c->at++;
    }
}

static bool take(cursor_t *c, char expected) {
    skip_space(c);
    if (c->at < c->end && *c->at == expected) {
        c->at++;
        return true;
    }
    return false;
}

static bool is_digit(char ch) {
    return ch >= '0' && ch <= '9';
}

static bool is_hex(char ch) {
    return is_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

static bool skip_string(cursor_t *c) {
    if (!take(c, '"')) {
        return false;
    }
    while (c->at < c->end) {
        const unsigned char ch = (unsigned char) *c->at;
        if (ch == '"') {
            c->at++;
            return true;
        }
        if (ch < 0x20) {
            return false;
        }
        if (ch == '\\') {
            if (c->end - c->at < 2) {
                return false;
            }
            const char kind = c->at[1];
            c->at += 2;
            if (kind == 'u') {
                for (int i = 0; i < 4; ++i, ++c->at) {
                    if (c->at >= c->end || !is_hex(*c->at)) {
                        return false;
                    }
                }
            } else if (strchr("\"\\/bfnrt", kind) == NULL || kind == '\0') {
                return false;
            }
            continue;
        }
        const size_t n = utf8_sequence((const unsigned char *) c->at, (size_t) (c->end - c->at));
        if (n == 0) {
            return false;
        }
        c->at += n;
    }
    return false;
}

static bool skip_digits(cursor_t *c) {
    const char *start = c->at;
    while (c->at < c->end && is_digit(*c->at)) {
        c->at++;
    }
    return c->at > start;
}

static bool skip_number(cursor_t *c) {
    if (c->at < c->end && *c->at == '-') {
        c->at++;
    }
    if (c->at < c->end && *c->at == '0') {
        c->at++;
    } else if (!skip_digits(c)) {
        return false;
    }
    if (c->at < c->end && *c->at == '.') {
        c->at++;
        if (!skip_digits(c)) {
            return false;
        }
    }
    if (c->at < c->end && (*c->at == 'e' || *c->at == 'E')) {
        c->at++;
        if (c->at < c->end && (*c->at == '+' || *c->at == '-')) {
            c->at++;
        }
        return skip_digits(c);
    }
    return true;
}

static bool skip_word(cursor_t *c, const char *word) {
    const size_t n = strlen(word);
    if ((size_t) (c->end - c->at) < n || memcmp(c->at, word, n) != 0) {
        return false;
    }
    c->at += n;
    return true;
}

static bool skip_value(cursor_t *c, int depth) {
    skip_space(c);
    if (c->at >= c->end || depth > MAX_DEPTH) {
        return false;
    }
    switch (*c->at) {
        case '"':
            return skip_string(c);
        case 't':
            return skip_word(c, "true");
        case 'f':
            return skip_word(c, "false");
        case 'n':
            return skip_word(c, "null");
        case '{':
        case '[': {
            const bool object = *c->at++ == '{';
            const char close = object ? '}' : ']';
            if (take(c, close)) {
                return true;
            }
            do {
                if (object && (!skip_string(c) || !take(c, ':'))) {
                    return false;
                }
                if (!skip_value(c, depth + 1)) {
                    return false;
                }
            } while (take(c, ','));
            return take(c, close);
        }
        default:
            return skip_number(c);
    }
}

bool plugin_json_valid(const char *text, size_t length) {
    if (text == NULL) {
        return false;
    }
    cursor_t c = {text, text + length};
    if (!skip_value(&c, 0)) {
        return false;
    }
    skip_space(&c);
    return c.at == c.end;
}

plugin_json_value_t plugin_json_get(plugin_json_value_t object, const char *key) {
    const plugin_json_value_t none = {NULL, 0};
    if (object.text == NULL) {
        return none;
    }
    cursor_t c = {object.text, object.text + object.length};
    const size_t key_length = strlen(key);
    if (!take(&c, '{')) {
        return none;
    }
    do {
        skip_space(&c);
        const char *name = c.at + 1;
        if (!skip_string(&c)) {
            return none;
        }
        const size_t name_length = (size_t) (c.at - 1 - name);
        if (!take(&c, ':')) {
            return none;
        }
        skip_space(&c);
        const char *value = c.at;
        if (!skip_value(&c, 0)) {
            return none;
        }
        if (name_length == key_length && memcmp(name, key, key_length) == 0) {
            return (plugin_json_value_t) {value, (size_t) (c.at - value)};
        }
    } while (take(&c, ','));
    return none;
}

bool plugin_json_is_object(plugin_json_value_t value) {
    cursor_t c = {value.text, value.text + value.length};
    return value.text != NULL && take(&c, '{');
}

bool plugin_json_int(plugin_json_value_t value, int64_t min, int64_t max, int64_t *out) {
    char text[32];
    if (value.text == NULL || value.length == 0 || value.length >= sizeof(text) ||
        !(is_digit(value.text[0]) || value.text[0] == '-')) {
        return false;
    }
    memcpy(text, value.text, value.length);
    text[value.length] = '\0';
    char *end = NULL;
    const long long number = strtoll(text, &end, 10);
    if (end == NULL || *end != '\0' || number < min || number > max) {
        return false;
    }
    *out = number;
    return true;
}

bool plugin_json_bool(plugin_json_value_t value, bool fallback) {
    if (value.text != NULL && value.length == 4 && memcmp(value.text, "true", 4) == 0) {
        return true;
    }
    if (value.text != NULL && value.length == 5 && memcmp(value.text, "false", 5) == 0) {
        return false;
    }
    return fallback;
}

static unsigned hex4(const char *s) {
    unsigned v = 0;
    for (int i = 0; i < 4; ++i) {
        const char ch = s[i];
        v = v * 16 + (unsigned) (is_digit(ch) ? ch - '0' : (ch | 0x20) - 'a' + 10);
    }
    return v;
}

bool plugin_json_copy(plugin_json_value_t value, char *out, size_t capacity) {
    if (value.text == NULL || value.length < 2 || value.text[0] != '"' || capacity == 0) {
        return false;
    }
    const char *at = value.text + 1, *end = value.text + value.length - 1;
    size_t used = 0;
    while (at < end) {
        char bytes[4];
        size_t n = 1;
        if (*at != '\\') {
            bytes[0] = *at++;
        } else if (at[1] != 'u') {
            static const char from[] = "\"\\/bfnrt", to[] = "\"\\/\b\f\n\r\t";
            const char *found = strchr(from, at[1]);
            bytes[0] = found != NULL ? to[found - from] : '?';
            at += 2;
        } else {
            unsigned cp = hex4(at + 2);
            at += 6;
            if (cp >= 0xD800 && cp < 0xDC00 && end - at >= 6 && at[0] == '\\' && at[1] == 'u' &&
                hex4(at + 2) >= 0xDC00 && hex4(at + 2) < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (hex4(at + 2) - 0xDC00);
                at += 6;
            } else if (cp == 0 || (cp >= 0xD800 && cp < 0xE000)) {
                cp = 0xFFFD;
            }
            if (cp < 0x80) {
                bytes[0] = (char) cp;
            } else if (cp < 0x800) {
                bytes[0] = (char) (0xC0 | (cp >> 6));
                bytes[1] = (char) (0x80 | (cp & 0x3F));
                n = 2;
            } else if (cp < 0x10000) {
                bytes[0] = (char) (0xE0 | (cp >> 12));
                bytes[1] = (char) (0x80 | ((cp >> 6) & 0x3F));
                bytes[2] = (char) (0x80 | (cp & 0x3F));
                n = 3;
            } else {
                bytes[0] = (char) (0xF0 | (cp >> 18));
                bytes[1] = (char) (0x80 | ((cp >> 12) & 0x3F));
                bytes[2] = (char) (0x80 | ((cp >> 6) & 0x3F));
                bytes[3] = (char) (0x80 | (cp & 0x3F));
                n = 4;
            }
        }
        if (used + n >= capacity) {
            return false;
        }
        memcpy(out + used, bytes, n);
        used += n;
    }
    out[used] = '\0';
    return true;
}
