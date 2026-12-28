#pragma once

#include <stdbool.h>

/*
 * Game controllers Windows has and SDL does not (Windows). Each way one was seen to go missing has its own answer:
 *
 *  - hidden from every program by HidHide, with nothing standing in for it: Eclipse is put on HidHide's list of allowed
 *    programs while it runs (pad_rescue_before_sdl);
 *  - an Xbox-type controller whose device lacks the "IG_" mark, which SDL's XInput does not have and its DirectInput
 *    leaves to XInput: DirectInput takes it (pad_rescue_after_sdl);
 *  - anything else Windows' own gaming interface (Windows.Gaming.Input) calls a gamepad: read from there and given to
 *    SDL as a virtual controller, so the rest of Eclipse needs no change (pad_rescue_pump);
 *  - an Xbox controller that is plugged in but not switched on: nothing can read it, so the user is told
 *    (pad_rescue_asleep).
 */

/** Before SDL's joystick subsystem starts. */
void pad_rescue_before_sdl(void);

/** Right after it started and before any controller is opened: may start it once more with other drivers. */
void pad_rescue_after_sdl(void);

/** Start watching. UI thread, after the two above. */
void pad_rescue_start(void);

/** UI thread, every loop: attach and detach virtual controllers. Cheap. */
void pad_rescue_pump(void);

/** An Xbox controller is plugged in but has not started, and there is no other Xbox controller. Refreshed every few s. */
bool pad_rescue_asleep(void);

/** Stop, detach everything, and take Eclipse off HidHide's list again if it was put there here. */
void pad_rescue_stop(void);
