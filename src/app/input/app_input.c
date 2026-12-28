#include "app_input.h"
#include "logging.h"
#include "app.h"
#include "input_gamepad_mapping.h"
#include "steam_triton.h"
#include "platform/pad_ownership.h"
#if defined(_WIN32)
#include "platform/windows/pad_rescue_win.h"
#endif

#include "lvgl/lv_sdl_drv_input.h"

void app_input_init(app_input_t *input, app_t *app) {
    input->app = app;
    if (app->settings.condb_path != NULL) {
        app_input_copy_initial_gamepad_mapping(&app->settings);
#if SDL_VERSION_ATLEAST(2, 0, 10) && !TARGET_ANDROID
        SDL_SetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE, app->settings.condb_path);
#endif
    }
#ifdef SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS
    /* SDL's A is the button PRINTED A on a Nintendo pad (SDL's own default, pinned against an environment
     * override): nintendo_layout decides from there whether that pad is swapped (input_gamepad.c). */
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "1");
#endif
    /* A previous run that crashed or was killed mid co-op may have left controllers hidden from
     * this PC (pad_ownership_win.c state file): undo that BEFORE SDL looks for them, or this run
     * misses them as well. No-op otherwise. */
    pad_own_startup_recover();
#if defined(_WIN32)
    pad_rescue_before_sdl();
    /* Xbox controllers through XInput, not raw input. With raw input on (SDL 2.32's default) SDL adds them ONLY from
     * there, and one that raw input cannot open is dropped without a word although XInput still has it: a user's log
     * listed their DualSense and not the Xbox pad beside it, which Steam Link did see (2026-12-24). Same picture made on
     * purpose, and gone with this hint, 2026-12-28. SDL turned raw input off by default for its own reason too: Windows
     * can stop reporting controllers there until a reboot (libsdl-org/SDL aa870d51). The price: four Xbox controllers at
     * most and no trigger rumble. */
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
#endif
    SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
#if defined(_WIN32)
    pad_rescue_after_sdl();
    pad_rescue_start();
#endif
#if TARGET_ANDROID
    /* The database is kept to choose from as each controller connects (input_gamepad_mapping.c). */
    app_input_load_gamepad_db(app->settings.condb_path);
#endif
    /* Steam Controller (2026) puck: SDL2 cannot see it; steam_triton.c presents its slots as
     * virtual game controllers (setting `steam_controller`). */
    steam_triton_init();
    input->max_num_gamepads = APP_GAMEPAD_SLOTS;
    input->gamepads_count = 0;
    for (int i = 0; i < input->max_num_gamepads; i++) {
        input->gamepads[i].instance_id = -1;
        input->gamepads[i].gs_id = -1;
    }
    input->activeGamepadMask = 0;
    input->blank_cursor_surface = SDL_CreateRGBSurface(0, 16, 16, 32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000);
    input->blank_cursor_surface->userdata = SDL_CreateColorCursor(input->blank_cursor_surface, 0, 0);
    if (input->blank_cursor_surface->userdata == NULL) {
        commons_log_warn("Input", "Failed to create blank cursor: %s", SDL_GetError());
    }
#if !SDL_VERSION_ATLEAST(2, 0, 10)
    SDL_GameControllerAddMappingsFromFile(app->settings.condb_path);
#endif
    app_input_init_gamepad_mapping(input, app->backend.executor, &app->settings);
}

void app_input_deinit(app_input_t *input) {
    app_input_deinit_gamepad_mapping(input);
    if (input->blank_cursor_surface->userdata != NULL) {
        SDL_FreeCursor(input->blank_cursor_surface->userdata);
    }
    SDL_FreeSurface(input->blank_cursor_surface);
#if defined(_WIN32)
    pad_rescue_stop();
#endif
    steam_triton_deinit();
    SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
}

void app_set_mouse_grab(app_input_t *input, bool grab) {
    input->grabbed = grab;
    bool absolute = app_configuration->absmouse;
#if !defined(TARGET_WEBOS)
    /* Ctrl+Alt+Shift+Z released the mouse: it stays released through focus changes until a click in the
     * stream or the combo again, as in moonlight-qt. */
    if (input->capture_released) {
        grab = false;
    }
    if (input->mouse_mode != APP_MOUSE_MODE_SETTING) {
        absolute = input->mouse_mode == APP_MOUSE_MODE_ABSOLUTE;
    }
#endif
    if (!app_configuration->hardware_mouse) {
        SDL_SetRelativeMouseMode(grab && !absolute ? SDL_TRUE : SDL_FALSE);
    }
#ifdef TARGET_WEBOS
    // Temporary workaround for webOS 9: https://github.com/mariotaku/moonlight-tv/issues/466
    if (input->app->os_info.version.major >= 9) {
        return;
    }
#endif
    SDL_ShowCursor(grab && !input->show_local_cursor ? SDL_FALSE : SDL_TRUE);
}

void app_input_reset_stream_overrides(app_input_t *input) {
    input->capture_released = false;
    input->window_grab_saved = false;
    input->mouse_mode = APP_MOUSE_MODE_SETTING;
    input->show_local_cursor = false;
}

#if !defined(TARGET_WEBOS)
void app_input_set_capture(app_input_t *input, bool captured) {
    SDL_Window *window = input->app->ui.window;
    if (!captured && !input->capture_released) {
        input->window_grab_saved = SDL_GetWindowGrab(window) == SDL_TRUE;
        SDL_SetWindowGrab(window, SDL_FALSE);
    } else if (captured && input->capture_released) {
        SDL_SetWindowGrab(window, input->window_grab_saved ? SDL_TRUE : SDL_FALSE);
    }
    input->capture_released = !captured;
    app_set_mouse_grab(input, captured ? true : input->grabbed);
}

bool app_input_toggle_mouse_mode(app_input_t *input) {
    /* Flip what is in force now, whichever of the setting or an earlier toggle decided it. */
    const bool relative = !(app_configuration->absmouse ? input->mouse_mode == APP_MOUSE_MODE_RELATIVE
                                                        : input->mouse_mode != APP_MOUSE_MODE_ABSOLUTE);
    input->mouse_mode = relative ? APP_MOUSE_MODE_RELATIVE : APP_MOUSE_MODE_ABSOLUTE;
    app_set_mouse_grab(input, input->grabbed);
    return relative;
}

bool app_input_toggle_local_cursor(app_input_t *input) {
    input->show_local_cursor = !input->show_local_cursor;
    app_set_mouse_grab(input, input->grabbed);
    return input->show_local_cursor;
}

bool app_input_toggle_pointer_lock(app_input_t *input) {
    SDL_Window *window = input->app->ui.window;
    const bool lock = SDL_GetWindowGrab(window) != SDL_TRUE;
    SDL_SetWindowGrab(window, lock ? SDL_TRUE : SDL_FALSE);
    return lock;
}
#endif

bool app_get_mouse_relative() {
    return SDL_GetRelativeMouseMode() == SDL_TRUE;
}
