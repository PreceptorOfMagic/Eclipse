/*
 * WHERE THE STREAM'S INPUT AND CONTROL CALLS GO: this process's own moonlight-common-c connection, or the session
 * provider of a plugin session (src/app/plugins), which owns its connections itself. moonlight-common-c's functions
 * may only be called while its connection is up, so everything the app sends during a stream goes through here.
 *
 * With no plugin session the inline functions are the LiSend*() calls and nothing else.
 */
#pragma once

#include <Limelight.h>
#include <SDL_atomic.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct stream_link_ops_t {
    int (*mouse_move)(short dx, short dy);
    int (*mouse_position)(short x, short y, short width, short height);
    int (*mouse_button)(char action, int button);
    /** In 1/120 of a wheel click. */
    int (*scroll)(short amount, bool horizontal);
    int (*keyboard)(short key_code, char action, char modifiers);
    int (*text)(const char *text, unsigned int length);
    int (*touch)(uint8_t type, uint32_t id, float x, float y, float pressure, float major, float minor,
                 uint16_t rotation);
    int (*pad_arrival)(uint8_t pad, uint16_t mask, uint8_t type, uint32_t buttons, uint16_t capabilities);
    int (*pad_state)(short pad, short mask, int buttons, unsigned char lt, unsigned char rt, short lx, short ly,
                     short rx, short ry);
    int (*pad_touch)(uint8_t pad, uint8_t type, uint32_t id, float x, float y, float pressure);
    int (*pad_motion)(uint8_t pad, uint8_t type, float x, float y, float z);
    void (*request_idr)(void);
    uint32_t (*feature_flags)(void);
    bool (*hdr_metadata)(PSS_HDR_METADATA metadata);
    bool (*rtt)(uint32_t *rtt, uint32_t *variance);
} stream_link_ops_t;

/** NULL: moonlight-common-c. Set by the session thread; the ops themselves live as long as the program. */
extern void *stream_link_ops;

static inline const stream_link_ops_t *stream_link_get(void) {
    return (const stream_link_ops_t *) SDL_AtomicGetPtr(&stream_link_ops);
}

static inline void stream_link_set(const stream_link_ops_t *ops) {
    SDL_AtomicSetPtr(&stream_link_ops, (void *) ops);
}

static inline int stream_send_mouse_move(short dx, short dy) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->mouse_move(dx, dy) : LiSendMouseMoveEvent(dx, dy);
}

static inline int stream_send_mouse_position(short x, short y, short width, short height) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->mouse_position(x, y, width, height) : LiSendMousePositionEvent(x, y, width, height);
}

static inline int stream_send_mouse_button(char action, int button) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->mouse_button(action, button) : LiSendMouseButtonEvent(action, button);
}

static inline int stream_send_scroll(signed char clicks) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->scroll((short) (clicks * 120), false) : LiSendScrollEvent(clicks);
}

static inline int stream_send_hscroll(signed char clicks) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->scroll((short) (clicks * 120), true) : LiSendHScrollEvent(clicks);
}

static inline int stream_send_high_res_scroll(short amount) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->scroll(amount, false) : LiSendHighResScrollEvent(amount);
}

static inline int stream_send_keyboard(short key_code, char action, char modifiers) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->keyboard(key_code, action, modifiers) : LiSendKeyboardEvent(key_code, action, modifiers);
}

static inline int stream_send_text(const char *text, unsigned int length) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->text(text, length) : LiSendUtf8TextEvent(text, length);
}

static inline int stream_send_touch(uint8_t type, uint32_t id, float x, float y, float pressure, float major,
                                    float minor, uint16_t rotation) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->touch(type, id, x, y, pressure, major, minor, rotation)
                       : LiSendTouchEvent(type, id, x, y, pressure, major, minor, rotation);
}

static inline int stream_send_pad_arrival(uint8_t pad, uint16_t mask, uint8_t type, uint32_t buttons,
                                          uint16_t capabilities) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->pad_arrival(pad, mask, type, buttons, capabilities)
                       : LiSendControllerArrivalEvent(pad, mask, type, buttons, capabilities);
}

static inline int stream_send_pad_state(short pad, short mask, int buttons, unsigned char lt, unsigned char rt,
                                        short lx, short ly, short rx, short ry) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->pad_state(pad, mask, buttons, lt, rt, lx, ly, rx, ry)
                       : LiSendMultiControllerEvent(pad, mask, buttons, lt, rt, lx, ly, rx, ry);
}

static inline int stream_send_pad_touch(uint8_t pad, uint8_t type, uint32_t id, float x, float y, float pressure) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->pad_touch(pad, type, id, x, y, pressure)
                       : LiSendControllerTouchEvent(pad, type, id, x, y, pressure);
}

static inline int stream_send_pad_motion(uint8_t pad, uint8_t type, float x, float y, float z) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->pad_motion(pad, type, x, y, z) : LiSendControllerMotionEvent(pad, type, x, y, z);
}

static inline void stream_request_idr(void) {
    const stream_link_ops_t *ops = stream_link_get();
    if (ops != NULL) {
        ops->request_idr();
    } else {
        LiRequestIdrFrame();
    }
}

static inline uint32_t stream_feature_flags(void) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->feature_flags() : LiGetHostFeatureFlags();
}

static inline bool stream_get_hdr_metadata(PSS_HDR_METADATA metadata) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->hdr_metadata(metadata) : LiGetHdrMetadata(metadata);
}

/** In a plugin session: what the provider last reported. False (and zeroes) until it has. */
static inline bool stream_get_rtt(uint32_t *rtt, uint32_t *variance) {
    const stream_link_ops_t *ops = stream_link_get();
    return ops != NULL ? ops->rtt(rtt, variance) : LiGetEstimatedRttInfo(rtt, variance);
}

#ifdef __cplusplus
}
#endif
