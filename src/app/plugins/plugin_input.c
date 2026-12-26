#include "plugin_input.h"

#include <SDL_mutex.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "plugin_json.h"

/* The SDK's own viewer allows 256. Eight controllers with motion sensors report far more than one, and a report is
 * about 1.5 KB at most, so leave room for a provider that spends a whole picture's time in one pump. */
#define QUEUE_LIMIT 1024
/* The SDK's "additional" report: every controller but the first, fifteen places. */
#define EXTRA_PADS 15

typedef enum {
    REPORT_PLAIN,
    REPORT_MOVE,        /* extended in place while it is the newest */
    REPORT_PAD,         /* replaced by the next one of the same pad with the same buttons */
    REPORT_EXTRAS,      /* likewise, for all the additional pads */
    REPORT_REFRESH,     /* one is enough */
    REPORT_PRESENTED,
} report_kind_t;

typedef struct report_t {
    struct report_t *next;
    report_kind_t kind;
    int dx, dy;
    char *json;         /* REPORT_MOVE has none until it is taken */
    size_t length;
} report_t;

typedef struct {
    bool present;
    uint8_t family;
    uint16_t capabilities;
    int buttons;
    unsigned char lt, rt;
    short lx, ly, rx, ry;
} pad_t;

static SDL_SpinLock lock;
static report_t *head, *tail;
static int queued;
static bool accepting, failed, touch_wanted;
static pad_t pads[EXTRA_PADS + 1];
static int wheel_rest[2];
static unsigned presented_count;
static int last_pad;
static SS_HDR_METADATA hdr;
static bool hdr_known;
static uint32_t rtt_ms, rtt_variance_ms;
static bool rtt_known;

/* All helpers below run with the lock held. */

static report_t *add(report_kind_t kind) {
    if (!accepting) {
        return NULL;
    }
    report_t *report = queued < QUEUE_LIMIT ? calloc(1, sizeof(report_t)) : NULL;
    if (report == NULL) {
        failed = true;
        return NULL;
    }
    report->kind = kind;
    if (tail != NULL) {
        tail->next = report;
    } else {
        head = report;
    }
    tail = report;
    queued++;
    return report;
}

static void fill(report_t *report, plugin_json_t *json) {
    if (json->failed || json->data == NULL) {
        failed = true;
    }
    if (report == NULL || json->failed) {
        plugin_json_free(json);
        return;
    }
    free(report->json);
    report->json = json->data;
    report->length = json->length;
}

static bool pads_same_buttons(const pad_t *a, const pad_t *b) {
    return a->present == b->present && a->family == b->family && a->capabilities == b->capabilities &&
           a->buttons == b->buttons;
}

static void write_state(plugin_json_t *json, const pad_t *pad) {
    plugin_json_raw(json, "{\"buttons\":%u,\"lt\":%u,\"rt\":%u,\"lx\":%d,\"ly\":%d,\"rx\":%d,\"ry\":%d}",
                    (unsigned) pad->buttons, pad->lt, pad->rt, pad->lx, pad->ly, pad->rx, pad->ry);
}

static void send_pad(bool replace) {
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"kind\":\"pad\",\"active\":%s,\"state\":", pads[0].present ? "true" : "false");
    write_state(&json, &pads[0]);
    plugin_json_raw(&json, "}");
    fill(replace && tail != NULL && tail->kind == REPORT_PAD ? tail : add(REPORT_PAD), &json);
}

static void send_extras(bool replace) {
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"kind\":\"additional\",\"pads\":[");
    for (int i = 1; i <= EXTRA_PADS; ++i) {
        if (i > 1) {
            plugin_json_raw(&json, ",");
        }
        if (!pads[i].present) {
            plugin_json_raw(&json, "null");
            continue;
        }
        /* "capabilities" is ours: the SDK's report leaves it out for every controller but the first. */
        plugin_json_raw(&json, "{\"family\":%u,\"battery_supported\":false,\"battery\":null,\"capabilities\":%u,"
                               "\"state\":", pads[i].family, pads[i].capabilities);
        write_state(&json, &pads[i]);
        plugin_json_raw(&json, "}");
    }
    plugin_json_raw(&json, "]}");
    fill(replace && tail != NULL && tail->kind == REPORT_EXTRAS ? tail : add(REPORT_EXTRAS), &json);
}

static void update_pad(int index, const pad_t *next) {
    const bool replace = pads_same_buttons(&pads[index], next);
    if (memcmp(&pads[index], next, sizeof(*next)) == 0) {
        return;
    }
    pads[index] = *next;
    last_pad = index;
    if (index == 0) {
        send_pad(replace);
    } else {
        send_extras(replace);
    }
}

/* ---- the calls ---- */

static int result(void) {
    const int rc = accepting && !failed ? 0 : -1;
    SDL_AtomicUnlock(&lock);
    return rc;
}

static int send_plain(plugin_json_t *json) {
    SDL_AtomicLock(&lock);
    fill(add(REPORT_PLAIN), json);
    return result();
}

static int mouse_move(short dx, short dy) {
    SDL_AtomicLock(&lock);
    report_t *report = tail != NULL && tail->kind == REPORT_MOVE && abs(tail->dx + dx) <= INT16_MAX &&
                       abs(tail->dy + dy) <= INT16_MAX ? tail : add(REPORT_MOVE);
    if (report != NULL && accepting) {
        report->dx += dx;
        report->dy += dy;
    }
    return result();
}

static int mouse_position(short x, short y, short width, short height) {
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"kind\":\"position\",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}", x, y, width, height);
    return send_plain(&json);
}

static int mouse_button(char action, int button) {
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"kind\":\"button\",\"button\":%d,\"down\":%s}", button,
                    action == BUTTON_ACTION_PRESS ? "true" : "false");
    return send_plain(&json);
}

static int scroll(short amount, bool horizontal) {
    SDL_AtomicLock(&lock);
    int *rest = &wheel_rest[horizontal ? 1 : 0];
    if ((*rest < 0) != (amount < 0)) {
        *rest = 0;      /* a turn the other way starts afresh */
    }
    *rest += amount;
    int clicks = *rest / 120;
    *rest -= clicks * 120;
    clicks = clicks > 127 ? 127 : clicks < -127 ? -127 : clicks;
    /* The SDK's report counts whole wheel clicks. "fine" is ours: the exact amount in 1/120 of a click, for a
     * provider that can pass it on (it then ignores x and y). A provider without it still gets every click. */
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"kind\":\"scroll\",\"x\":%d,\"y\":%d,\"fine\":[%d,%d]}", horizontal ? clicks : 0,
                    horizontal ? 0 : clicks, horizontal ? amount : 0, horizontal ? 0 : amount);
    fill(add(REPORT_PLAIN), &json);
    return result();
}

static int keyboard(short key_code, char action, char modifiers) {
    plugin_json_t json = {0};
    /* The low byte is the Windows virtual key; moonlight-common-c's 0x80 above it is not part of the SDK's report. */
    plugin_json_raw(&json, "{\"kind\":\"key\",\"code\":%d,\"down\":%s,\"modifiers\":%d}", key_code & 0xFF,
                    action == KEY_ACTION_DOWN ? "true" : "false", modifiers);
    return send_plain(&json);
}

static int text(const char *value, unsigned int length) {
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"kind\":\"text\",\"text\":");
    plugin_json_string(&json, value, length);
    plugin_json_raw(&json, "}");
    return send_plain(&json);
}

/** A device's reading: one bad sample is no reason to end the session, so it reads as zero. */
static void reading(plugin_json_t *json, float value) {
    plugin_json_number(json, isfinite(value) ? value : 0);
}

static void member(plugin_json_t *json, const char *name, float value) {
    plugin_json_raw(json, ",\"%s\":", name);
    reading(json, value);
}

static int touch(uint8_t type, uint32_t id, float x, float y, float pressure, float major, float minor,
                 uint16_t rotation) {
    if (!touch_wanted) {
        return LI_ERR_UNSUPPORTED;
    }
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"kind\":\"contact\",\"pen\":false,\"phase\":%u,\"id\":%u", type, id);
    member(&json, "x", x);
    member(&json, "y", y);
    member(&json, "pressure", pressure);
    member(&json, "major", major);
    member(&json, "minor", minor);
    plugin_json_raw(&json, ",\"rotation\":%u,\"tool\":0,\"buttons\":0,\"tilt\":%u}", rotation, LI_TILT_UNKNOWN);
    return send_plain(&json);
}

static int pad_arrival(uint8_t index, uint16_t mask, uint8_t type, uint32_t buttons, uint16_t capabilities) {
    (void) mask;
    (void) buttons;
    if (index > EXTRA_PADS) {
        return -1;
    }
    SDL_AtomicLock(&lock);
    pad_t next = pads[index];
    next.present = true;
    next.family = type;
    next.capabilities = capabilities;
    if (index == 0 && accepting) {
        plugin_json_t json = {0};
        plugin_json_raw(&json, "{\"kind\":\"controller\",\"family\":%u,\"touchpad\":%s,\"capabilities\":%u}", type,
                        capabilities & LI_CCAP_TOUCHPAD ? "true" : "false", capabilities);
        fill(add(REPORT_PLAIN), &json);
    }
    if (accepting) {
        update_pad(index, &next);
    }
    return result();
}

static int pad_state(short index, short mask, int buttons, unsigned char lt, unsigned char rt, short lx, short ly,
                     short rx, short ry) {
    if (index < 0 || index > EXTRA_PADS) {
        return -1;
    }
    SDL_AtomicLock(&lock);
    pad_t next;
    memset(&next, 0, sizeof(next));     /* padding too: update_pad compares whole records */
    next.present = (mask & (1 << index)) != 0;
    if (next.present) {
        next.family = pads[index].family;
        next.capabilities = pads[index].capabilities;
        next.buttons = buttons;
        next.lt = lt;
        next.rt = rt;
        next.lx = lx;
        next.ly = ly;
        next.rx = rx;
        next.ry = ry;
    }
    if (accepting) {
        update_pad(index, &next);
    }
    return result();
}

static int pad_touch(uint8_t index, uint8_t type, uint32_t id, float x, float y, float pressure) {
    const char *phase = type == LI_TOUCH_EVENT_DOWN ? "down" : type == LI_TOUCH_EVENT_MOVE ? "move" : "up";
    plugin_json_t json = {0};
    /* "pad" is ours, here and below: the SDK only ever reports the first controller's touchpad and sensors. */
    plugin_json_raw(&json, "{\"kind\":\"pad_touch\",\"pad\":%u,\"surface\":0,\"finger\":%u,\"phase\":\"%s\"", index,
                    id, phase);
    member(&json, "x", x);
    member(&json, "y", y);
    member(&json, "pressure", pressure);
    plugin_json_raw(&json, "}");
    return send_plain(&json);
}

static int pad_motion(uint8_t index, uint8_t type, float x, float y, float z) {
    plugin_json_t json = {0};
    plugin_json_raw(&json, "{\"kind\":\"motion\",\"pad\":%u,\"sensor\":%u,\"value\":[", index, type);
    reading(&json, x);
    plugin_json_raw(&json, ",");
    reading(&json, y);
    plugin_json_raw(&json, ",");
    reading(&json, z);
    plugin_json_raw(&json, "]}");
    return send_plain(&json);
}

static void request_idr(void) {
    SDL_AtomicLock(&lock);
    if (tail == NULL || tail->kind != REPORT_REFRESH) {
        plugin_json_t json = {0};
        plugin_json_raw(&json, "{\"kind\":\"refresh\"}");
        fill(add(REPORT_REFRESH), &json);
    }
    SDL_AtomicUnlock(&lock);
}

static uint32_t feature_flags(void) {
    return LI_FF_CONTROLLER_TOUCH_EVENTS | (touch_wanted ? LI_FF_PEN_TOUCH_EVENTS : 0);
}

static bool hdr_metadata(PSS_HDR_METADATA out) {
    SDL_AtomicLock(&lock);
    const bool known = hdr_known;
    if (known) {
        *out = hdr;
    }
    SDL_AtomicUnlock(&lock);
    return known;
}

static bool rtt(uint32_t *value, uint32_t *variance) {
    SDL_AtomicLock(&lock);
    const bool known = rtt_known;
    *value = rtt_ms;
    *variance = rtt_variance_ms;
    SDL_AtomicUnlock(&lock);
    return known;
}

const stream_link_ops_t plugin_input_ops = {
        .mouse_move = mouse_move,
        .mouse_position = mouse_position,
        .mouse_button = mouse_button,
        .scroll = scroll,
        .keyboard = keyboard,
        .text = text,
        .touch = touch,
        .pad_arrival = pad_arrival,
        .pad_state = pad_state,
        .pad_touch = pad_touch,
        .pad_motion = pad_motion,
        .request_idr = request_idr,
        .feature_flags = feature_flags,
        .hdr_metadata = hdr_metadata,
        .rtt = rtt,
};

/* ---- the session thread's side ---- */

void plugin_input_open(bool contacts) {
    SDL_AtomicLock(&lock);
    report_t *old = head;
    head = tail = NULL;
    queued = 0;
    failed = false;
    accepting = true;
    touch_wanted = contacts;
    memset(pads, 0, sizeof(pads));
    memset(wheel_rest, 0, sizeof(wheel_rest));
    presented_count = 0;
    last_pad = 0;
    hdr_known = false;
    rtt_ms = rtt_variance_ms = 0;
    rtt_known = false;
    SDL_AtomicUnlock(&lock);
    while (old != NULL) {
        report_t *next = old->next;
        free(old->json);
        free(old);
        old = next;
    }
}

void plugin_input_close(void) {
    SDL_AtomicLock(&lock);
    accepting = false;
    SDL_AtomicUnlock(&lock);
}

char *plugin_input_take(size_t *length) {
    SDL_AtomicLock(&lock);
    report_t *report = head;
    if (report != NULL) {
        head = report->next;
        if (head == NULL) {
            tail = NULL;
        }
        queued--;
    }
    SDL_AtomicUnlock(&lock);
    if (report == NULL) {
        return NULL;
    }
    plugin_json_t json = {report->json, report->length, 0, false};
    if (report->kind == REPORT_MOVE) {
        plugin_json_raw(&json, "{\"kind\":\"move\",\"x\":%d,\"y\":%d}", report->dx, report->dy);
    } else if (report->kind == REPORT_PRESENTED) {
        plugin_json_raw(&json, "{\"kind\":\"presented\",\"count\":%d}", report->dx);
    }
    free(report);
    if (json.failed || json.data == NULL) {
        plugin_json_free(&json);
        SDL_AtomicLock(&lock);
        failed = true;
        SDL_AtomicUnlock(&lock);
        return NULL;
    }
    *length = json.length;
    return json.data;
}

bool plugin_input_failed(void) {
    SDL_AtomicLock(&lock);
    const bool value = failed;
    SDL_AtomicUnlock(&lock);
    return value;
}

int plugin_input_last_pad(void) {
    SDL_AtomicLock(&lock);
    const int value = last_pad;
    SDL_AtomicUnlock(&lock);
    return value;
}

void plugin_input_presented(unsigned count) {
    SDL_AtomicLock(&lock);
    if (count != presented_count) {
        presented_count = count;
        report_t *report = tail != NULL && tail->kind == REPORT_PRESENTED ? tail : add(REPORT_PRESENTED);
        if (report != NULL) {
            report->dx = (int) count;
        }
    }
    SDL_AtomicUnlock(&lock);
}

void plugin_input_set_hdr_metadata(const SS_HDR_METADATA *metadata) {
    SDL_AtomicLock(&lock);
    hdr_known = metadata != NULL;
    if (metadata != NULL) {
        hdr = *metadata;
    }
    SDL_AtomicUnlock(&lock);
}

void plugin_input_set_rtt(uint32_t rtt, uint32_t variance) {
    SDL_AtomicLock(&lock);
    rtt_ms = rtt;
    rtt_variance_ms = variance;
    rtt_known = true;
    SDL_AtomicUnlock(&lock);
}
