#pragma once

#include <stdbool.h>
#include <Limelight.h>
#include <SDL_events.h>
#include <SDL_timer.h>
#include <SDL_atomic.h>

#include "config.h"
#include "input/input_gamepad.h"

#if FEATURE_INPUT_EVMOUSE

#include "session_evmouse.h"

#endif

typedef struct app_input_t app_input_t;
typedef struct session_config_t session_config_t;
typedef struct session_t session_t;

typedef struct session_input_vmouse_t {
    struct {
        bool active;
        short x, y;
        bool l, r;
        bool modifier;
    } state;
    SDL_TimerID timer_id;
    /* IN CO-OP THE STICK POINTS LIKE THE MAGIC REMOTE (session_virt_mouse.c). The timer thread adds
     * its deltas to pending_*; the UI thread, which owns the co-op pointer, applies them to x/y. */
    struct stream_input_t *input;
    SDL_atomic_t coop, posted, pending_x, pending_y, pending_scroll;
    /** UI thread only: the pointer's place in the composite, in host pixels, once it has one. */
    int x, y;
    bool placed;
} session_input_vmouse_t;

typedef struct stream_input_t {
    session_t *session;
    app_input_t *input;
    bool started;
    uint16_t announcedGamepadMask;
    bool remoteOkPressed;
    uint32_t remoteOkPressedAt;
    char remoteOkModifiers;
    /* Android TV remote Back: tap = Escape, hold = overlay (session_keyboard.c). */
    bool remoteBackPressed;
    uint32_t remoteBackPressedAt;
    char remoteBackModifiers;
    bool pointerGestureActive;
    bool pointerGestureDragging;
    bool pointerGestureLeftDown;
    uint32_t pointerGesturePressTime;
    int pointerGestureStartX;
    int pointerGestureStartY;
    bool view_only, no_sdl_mouse;
    uint8_t stick_deadzone;
    session_input_vmouse_t vmouse;
#if FEATURE_INPUT_EVMOUSE
    session_evmouse_t evmouse;
#endif
} stream_input_t;

void session_input_init(stream_input_t *input, session_t *session, app_input_t *app_input,
                        const session_config_t *settings);

void session_input_deinit(stream_input_t *input);

void session_input_interrupt(stream_input_t *input);

void session_input_started(stream_input_t *input);

void session_input_stopped(stream_input_t *input);

/** Logs what each controller sent during this stream and starts counting anew. */
void session_gamepad_traffic_end(void);

void session_input_screen_keyboard_opened(stream_input_t *input);

void session_input_screen_keyboard_closed(stream_input_t *input);

/** Release any keys still marked down (host + local state). Call after soft keyboard closes to fix stuck input. */
void stream_input_flush_pressed_keys(stream_input_t *input);

void stream_input_send_gamepad_arrive(stream_input_t *input, app_gamepad_state_t *gamepad);

/** Close the Start wheel (start_wheel.h) without acting: the stream menu or the keyboard opened another way. */
void stream_input_cancel_start_wheel(void);

/** Announce again, to the second co-op PC, the controllers routed to it (once its session is up). */
void stream_input_reannounce_peer_gamepads(stream_input_t *input);
#if TARGET_ANDROID

/** Press and let go of the first controller's Guide button on the host (the stream menu's Guide button). */
void stream_input_send_guide(stream_input_t *input);
#endif

void stream_input_handle_key(stream_input_t *input, const SDL_KeyboardEvent *event);

void stream_input_handle_text(stream_input_t *input, const SDL_TextInputEvent *event);

/** Send a keyboard event directly to the host (for soft keyboard). Bypasses SDL. */
void stream_input_send_key_event(stream_input_t *input, short keyCode, bool keyDown, char modifiers);

void stream_input_handle_cbutton(stream_input_t *input, const SDL_ControllerButtonEvent *event);

void stream_input_handle_caxis(stream_input_t *input, const SDL_ControllerAxisEvent *event);

void stream_input_handle_csensor(stream_input_t *input, const SDL_ControllerSensorEvent *event);

void stream_input_handle_ctouchpad(stream_input_t *input, const SDL_ControllerTouchpadEvent *event);

void stream_input_handle_cdevice(stream_input_t *input, const SDL_ControllerDeviceEvent *event);

void stream_input_handle_jdevice(stream_input_t *input, const SDL_JoyDeviceEvent *event);

void stream_input_handle_mmotion(stream_input_t *input, const SDL_MouseMotionEvent *event, bool hw_mouse);

void stream_input_handle_mbutton(stream_input_t *input, const SDL_MouseButtonEvent *event);

void stream_input_handle_mwheel(stream_input_t *input, const SDL_MouseWheelEvent *event);

void stream_input_handle_touch(const stream_input_t *input, const SDL_TouchFingerEvent *event);