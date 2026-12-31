#define COBJMACROS

#include "present_guard_win.h"

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi.h>

/* The interface ids, here so that nothing more has to be linked. */
static const GUID IID_SURFACE = {0xcafcb56c, 0x6ac3, 0x4889, {0xbf, 0x47, 0x9e, 0x23, 0xbb, 0xd2, 0x60, 0xec}};
static const GUID IID_CHAIN = {0x310d36a0, 0xd2e7, 0x4c0a, {0xaa, 0x04, 0x6a, 0x9d, 0x23, 0xb8, 0x88, 0x6a}};

static SDL_sem *refresh_asked = NULL;
static SDL_atomic_t refresh_passed;
static bool owed = false;               /* UI thread: the last picture was refused */
static Uint32 owed_since = 0;
static bool again = false;               /* UI thread: the present that follows is a repeat of ours */
static unsigned refused = 0;

/* A GRAPHICS CHIP THAT IS BEHIND refuses most pictures, and drawing each of them again made it fall further behind
 * (HD 4600, 1080p co-op: 9 new pictures a second instead of 23). There the next one of the stream is on its way
 * anyway: draw again only when nothing has come for a while. Judged over the last COUNTED pictures. */
#define COUNTED 64u
#define NOTHING_CAME_MS 25u
static SDL_atomic_t behind;

/* IN MOTION THE NEXT PICTURE REPLACES A REFUSED ONE. Drawing the refused one again takes the refresh its successor needs,
 * which is refused in turn, and so on: smooth, but every picture a refresh late for as long as the motion lasts. So while
 * pictures come regularly, one is drawn again only when its successor is overdue. */
static Uint32 last_picture = 0;
static float picture_gap = 100.0f;      /* average, ms */

static void note_picture(Uint32 now) {
    const Uint32 gap = now - last_picture;
    picture_gap += ((float) (gap < 100u ? gap : 100u) - picture_gap) / 4.0f;
    last_picture = now;
}

static Uint32 successor_ms(void) {
    if (SDL_AtomicGet(&behind)) { return NOTHING_CAME_MS; }
    if (picture_gap >= (float) NOTHING_CAME_MS) { return 0; }       /* a still screen: nothing is on its way */
    const Uint32 wait = (Uint32) (picture_gap * 1.5f) + 1u;
    return wait < NOTHING_CAME_MS ? wait : NOTHING_CAME_MS;
}
static unsigned counted = 0, counted_refused = 0;

static void count(bool was_refused) {
    counted++;
    counted_refused += was_refused ? 1u : 0u;
    if (counted == COUNTED) {
        SDL_AtomicSet(&behind, counted_refused * 3u > COUNTED ? 1 : 0);
        counted = counted_refused = 0;
    }
}

/* Waits for the compositor off the UI thread, which has the controllers to read. */
static int SDLCALL refresh_main(void *arg) {
    (void) arg;
    for (;;) {
        SDL_SemWait(refresh_asked);
        while (SDL_SemTryWait(refresh_asked) == 0) {}
        if (SDL_AtomicGet(&behind)) {
            SDL_Delay(NOTHING_CAME_MS);
        } else if (FAILED(DwmFlush())) {
            SDL_Delay(8);
        }
        SDL_AtomicSet(&refresh_passed, 1);
    }
    return 0;
}

static bool ask_for_refresh(void) {
    if (refresh_asked == NULL) {
        SDL_sem *sem = SDL_CreateSemaphore(0);
        if (sem == NULL) {
            return false;
        }
        refresh_asked = sem;
        SDL_Thread *thread = SDL_CreateThread(refresh_main, "refresh", NULL);
        if (thread == NULL) {
            refresh_asked = NULL;
            SDL_DestroySemaphore(sem);
            return false;
        }
        SDL_DetachThread(thread);
    }
    SDL_AtomicSet(&refresh_passed, 0);
    SDL_SemPost(refresh_asked);
    return true;
}

/* The window's swap chain. SDL 2 has no call for it, but the window's picture is bound as the render target here and
 * knows which chain it belongs to. Looked up every time: SDL makes a new one after a device reset. */
static IDXGISwapChain *window_chain(SDL_Renderer *renderer) {
    ID3D11Device *device = SDL_RenderGetD3D11Device(renderer);      /* a reference; NULL for another renderer */
    if (device == NULL) {
        SDL_ClearError();
        return NULL;
    }
    IDXGISwapChain *chain = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11RenderTargetView *view = NULL;
    ID3D11Resource *picture = NULL;
    IDXGISurface *surface = NULL;
    SDL_RenderFlush(renderer);
    ID3D11Device_GetImmediateContext(device, &context);
    ID3D11DeviceContext_OMGetRenderTargets(context, 1, &view, NULL);
    if (view != NULL) {
        ID3D11RenderTargetView_GetResource(view, &picture);
    }
    if (picture != NULL && SUCCEEDED(ID3D11Resource_QueryInterface(picture, &IID_SURFACE, (void **) &surface)) &&
        FAILED(IDXGISurface_GetParent(surface, &IID_CHAIN, (void **) &chain))) {
        chain = NULL;
    }
    /* Nothing of the window's picture may be held on to: resizing the window needs it free. */
    if (surface != NULL) { IDXGISurface_Release(surface); }
    if (picture != NULL) { ID3D11Resource_Release(picture); }
    if (view != NULL) { ID3D11RenderTargetView_Release(view); }
    ID3D11DeviceContext_Release(context);
    ID3D11Device_Release(device);
    return chain;
}

void present_guard_present(SDL_Renderer *renderer) {
    IDXGISwapChain *chain = window_chain(renderer);
    UINT before = 0, after = 0;
    const bool known = chain != NULL && SUCCEEDED(IDXGISwapChain_GetLastPresentCount(chain, &before));
    SDL_RenderPresent(renderer);
    /* Only a picture that Windows took is counted. */
    owed = known && SUCCEEDED(IDXGISwapChain_GetLastPresentCount(chain, &after)) && after == before && ask_for_refresh();
    count(owed);
    owed_since = SDL_GetTicks();
    if (again) {
        again = false;      /* the same picture once more says nothing about the pace */
    } else {
        note_picture(owed_since);
    }
    if (owed) {
        refused++;
    }
    if (chain != NULL) {
        IDXGISwapChain_Release(chain);
    }
}

bool present_guard_due(void) {
    if (!owed || !SDL_AtomicGet(&refresh_passed) || !SDL_TICKS_PASSED(SDL_GetTicks(), owed_since + successor_ms())) {
        return false;
    }
    owed = false;
    again = true;
    return true;
}

unsigned present_guard_refused(void) {
    return refused;
}
