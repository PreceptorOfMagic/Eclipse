#include "coop_json.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Deep enough for every documented message; a bound, so hostile nesting cannot exhaust the stack. */
#define MAX_DEPTH 16

static const char *skip_space(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
        ++p;
    }
    return p;
}

static const char *skip_string(const char *p, const char *end) {
    for (++p; p < end; ++p) {
        if (*p == '\\') {
            ++p;
        } else if (*p == '"') {
            return p + 1;
        } else if ((unsigned char) *p < 0x20) {
            return NULL;
        }
    }
    return NULL;
}

static bool is_number_char(char c) {
    return (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E';
}

/** One past the value starting at @p p, or NULL when it is malformed. */
static const char *skip_value(const char *p, const char *end, int depth) {
    if (p >= end || depth > MAX_DEPTH) {
        return NULL;
    }
    if (*p == '"') {
        return skip_string(p, end);
    }
    if (*p == '{' || *p == '[') {
        const bool object = *p == '{';
        const char close = object ? '}' : ']';
        p = skip_space(p + 1, end);
        if (p < end && *p == close) {
            return p + 1;
        }
        for (;;) {
            if (object) {
                if (p >= end || *p != '"' || (p = skip_string(p, end)) == NULL) {
                    return NULL;
                }
                p = skip_space(p, end);
                if (p >= end || *p != ':') {
                    return NULL;
                }
                p = skip_space(p + 1, end);
            }
            if ((p = skip_value(p, end, depth + 1)) == NULL) {
                return NULL;
            }
            p = skip_space(p, end);
            if (p >= end) {
                return NULL;
            }
            if (*p == close) {
                return p + 1;
            }
            if (*p != ',') {
                return NULL;
            }
            p = skip_space(p + 1, end);
        }
    }
    static const char *const words[] = {"true", "false", "null"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        const size_t n = strlen(words[i]);
        if ((size_t) (end - p) >= n && memcmp(p, words[i], n) == 0) {
            return p + n;
        }
    }
    const char *start = p;
    while (p < end && is_number_char(*p)) {
        ++p;
    }
    return p > start ? p : NULL;
}

coop_json_t coop_json_parse(const void *text, size_t len) {
    const coop_json_t none = {NULL, 0};
    if (text == NULL) {
        return none;
    }
    const char *end = (const char *) text + len;
    const char *start = skip_space(text, end);
    const char *stop = skip_value(start, end, 0);
    if (stop == NULL || skip_space(stop, end) != end) {
        return none;
    }
    return (coop_json_t) {start, (size_t) (stop - start)};
}

coop_json_t coop_json_get(coop_json_t object, const char *key) {
    const coop_json_t none = {NULL, 0};
    if (object.at == NULL || *object.at != '{') {
        return none;
    }
    const char *end = object.at + object.len;
    const size_t want = strlen(key);
    const char *p = skip_space(object.at + 1, end);
    while (p < end && *p == '"') {
        const char *name = p + 1;
        const char *after = skip_string(p, end);
        const size_t name_len = (size_t) (after - 1 - name);
        p = skip_space(skip_space(after, end) + 1, end);
        const char *stop = skip_value(p, end, 1);
        if (name_len == want && memcmp(name, key, want) == 0) {
            return (coop_json_t) {p, (size_t) (stop - p)};
        }
        p = skip_space(stop, end);
        if (p < end && *p == ',') {
            p = skip_space(p + 1, end);
        }
    }
    return none;
}

coop_json_t coop_json_at(coop_json_t array, size_t index) {
    const coop_json_t none = {NULL, 0};
    if (array.at == NULL || *array.at != '[') {
        return none;
    }
    const char *end = array.at + array.len;
    const char *p = skip_space(array.at + 1, end);
    while (p < end && *p != ']') {
        const char *stop = skip_value(p, end, 1);
        if (index-- == 0) {
            return (coop_json_t) {p, (size_t) (stop - p)};
        }
        p = skip_space(stop, end);
        if (p < end && *p == ',') {
            p = skip_space(p + 1, end);
        }
    }
    return none;
}

bool coop_json_null(coop_json_t value) {
    return value.at == NULL || (value.len == 4 && memcmp(value.at, "null", 4) == 0);
}

double coop_json_num(coop_json_t value, double fallback) {
    char text[64];
    if (value.at == NULL || value.len >= sizeof(text) || !is_number_char(*value.at)) {
        return fallback;
    }
    memcpy(text, value.at, value.len);
    text[value.len] = '\0';
    char *end = NULL;
    const double number = strtod(text, &end);
    return end == text + value.len ? number : fallback;
}

bool coop_json_bool(coop_json_t value, bool fallback) {
    if (value.at != NULL && value.len == 4 && memcmp(value.at, "true", 4) == 0) {
        return true;
    }
    if (value.at != NULL && value.len == 5 && memcmp(value.at, "false", 5) == 0) {
        return false;
    }
    return fallback;
}

static bool hex4(const char *p, const char *end, uint32_t *out) {
    if (end - p < 4) {
        return false;
    }
    char digits[5] = {p[0], p[1], p[2], p[3], '\0'};
    char *stop = NULL;
    *out = (uint32_t) strtoul(digits, &stop, 16);
    return stop == digits + 4;
}

static size_t put_utf8(uint32_t c, char out[4]) {
    if (c < 0x80) {
        out[0] = (char) c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char) (0xC0 | (c >> 6));
        out[1] = (char) (0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char) (0xE0 | (c >> 12));
        out[1] = (char) (0x80 | ((c >> 6) & 0x3F));
        out[2] = (char) (0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char) (0xF0 | (c >> 18));
    out[1] = (char) (0x80 | ((c >> 12) & 0x3F));
    out[2] = (char) (0x80 | ((c >> 6) & 0x3F));
    out[3] = (char) (0x80 | (c & 0x3F));
    return 4;
}

bool coop_json_str(coop_json_t value, char *out, size_t cap) {
    if (cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (value.at == NULL || *value.at != '"') {
        return false;
    }
    const char *p = value.at + 1, *end = value.at + value.len - 1;
    size_t n = 0;
    while (p < end) {
        char piece[4];
        size_t count = 1;
        piece[0] = *p++;
        if (piece[0] == '\\') {
            const char escape = *p++;
            switch (escape) {
                case 'n': piece[0] = '\n'; break;
                case 't': piece[0] = '\t'; break;
                case 'r': piece[0] = '\r'; break;
                case 'b': piece[0] = '\b'; break;
                case 'f': piece[0] = '\f'; break;
                case 'u': {
                    uint32_t c = 0, low = 0;
                    if (!hex4(p, end, &c) || c == 0) {
                        out[0] = '\0';
                        return false;
                    }
                    p += 4;
                    if (c >= 0xD800 && c < 0xDC00) {
                        if (end - p < 6 || p[0] != '\\' || p[1] != 'u' || !hex4(p + 2, end, &low) || low < 0xDC00 ||
                            low > 0xDFFF) {
                            out[0] = '\0';
                            return false;
                        }
                        c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                        p += 6;
                    }
                    count = put_utf8(c, piece);
                    break;
                }
                default: piece[0] = escape; break;     /* \" \\ \/ */
            }
        }
        if (n + count >= cap) {
            out[0] = '\0';
            return false;
        }
        memcpy(out + n, piece, count);
        n += count;
    }
    out[n] = '\0';
    return true;
}

bool coop_json_quote(const char *text, char *out, size_t cap) {
    size_t n = 0;
    if (cap < 3) {
        return false;
    }
    out[n++] = '"';
    for (const char *p = text; *p != '\0'; ++p) {
        char piece[8];
        const unsigned char c = (unsigned char) *p;
        if (c == '"' || c == '\\') {
            snprintf(piece, sizeof(piece), "\\%c", c);
        } else if (c < 0x20) {
            snprintf(piece, sizeof(piece), "\\u%04x", c);
        } else {
            snprintf(piece, sizeof(piece), "%c", c);
        }
        const size_t count = strlen(piece);
        if (n + count + 2 > cap) {
            return false;
        }
        memcpy(out + n, piece, count);
        n += count;
    }
    out[n++] = '"';
    out[n] = '\0';
    return true;
}
