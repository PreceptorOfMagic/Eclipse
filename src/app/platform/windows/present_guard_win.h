#pragma once

#include <stdbool.h>
#include <SDL.h>

/**
 * SDL_RenderPresent(), and it notices when Windows did not take the picture.
 *
 * SDL 2's Direct3D 11 renderer without vsync presents with DXGI_PRESENT_DO_NOT_WAIT and ignores the answer "still
 * drawing", which comes whenever the previous picture has not reached the screen yet. The picture is then lost, and
 * nobody knows: with a game it is one frame, but on a still screen -- a menu, Steam's Big Picture -- nothing follows
 * it, and what the player's press changed was not shown until the host repeated the picture ~95 ms later. Measured
 * 2026-12-31 at 4K60: 20% of button presses, 155 ms to the screen instead of 55.
 */
void present_guard_present(SDL_Renderer *renderer);

/** True once, after the next screen refresh, when the last picture was refused: draw it again. UI thread. */
bool present_guard_due(void);

/** Pictures refused since the start, for the log. */
unsigned present_guard_refused(void);
