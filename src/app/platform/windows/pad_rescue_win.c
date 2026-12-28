/* See pad_rescue_win.h. The cases were made one by one with virtual controllers on 2026-12-28. */
#include "pad_rescue_win.h"

#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.gaming.input.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>

#include "logging.h"
#include "platform/pad_ownership.h"

typedef __x_ABI_CWindows_CGaming_CInput_CIGamepad IGamepadW;
typedef __x_ABI_CWindows_CGaming_CInput_CIGamepadStatics IGamepadStaticsW;
typedef __x_ABI_CWindows_CGaming_CInput_CIRawGameController IRawW;
typedef __x_ABI_CWindows_CGaming_CInput_CIRawGameControllerStatics IRawStaticsW;
typedef __x_ABI_CWindows_CGaming_CInput_CIGameController IGameControllerW;
typedef __FIVectorView_1_Windows__CGaming__CInput__CGamepad IGamepadListW;
typedef struct __x_ABI_CWindows_CGaming_CInput_CGamepadReading reading_t;
typedef struct __x_ABI_CWindows_CGaming_CInput_CGamepadVibration vibration_t;

#define RESCUE_MAX 4
#define WGI_MAX 16
#define LIST_INTERVAL_MS 1000
#define READ_INTERVAL_MS 4
#define ASLEEP_INTERVAL_MS 5000
/* Seen missing this many lists in a row: SDL and Windows notice a new controller at slightly different times. */
#define MISSING_ROUNDS 3

typedef struct pad_id_t {
    Uint16 vendor, product;
} pad_id_t;

typedef struct rescue_t {
    IGamepadW *pad;           /* watcher's reference; NULL = slot free */
    pad_id_t id;
    SDL_Joystick *joystick;   /* attached by the pump, fed by the watcher (under g_lock) */
    bool wanted;
    SDL_atomic_t rumble;      /* (low << 16) | high */
    int rumble_sent;
} rescue_t;

static rescue_t g_slots[RESCUE_MAX];
static SDL_mutex *g_lock;
static SDL_Thread *g_thread;
static SDL_atomic_t g_stop, g_asleep;

/* ------------------------------------------------------------------ what raw input lists */

typedef struct raw_pad_t {
    pad_id_t id;
    bool marked;       /* "IG_": an XInput-type device */
    bool blocked;      /* access denied: hidden by HidHide */
    bool emulated;     /* made by ViGEmBus: a remapping program's stand-in */
} raw_pad_t;

static bool made_by_vigem(const char *path) {
    /* \\?\HID#VID_045E&PID_028E&IG_00#3&...&0000#{class} -> HID\VID_045E&PID_028E&IG_00\3&...&0000 */
    char id[512];
    if (strlen(path) < 5) {
        return false;
    }
    SDL_strlcpy(id, path + 4, sizeof(id));
    char *end = strstr(id, "#{4d1e55b2");
    if (end == NULL) {
        end = strstr(id, "#{4D1E55B2");
    }
    if (end == NULL) {
        return false;
    }
    *end = 0;
    for (char *c = id; *c != 0; c++) {
        if (*c == '#') {
            *c = '\\';
        }
    }
    DEVINST dev;
    if (CM_Locate_DevNodeA(&dev, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
        return false;
    }
    for (int depth = 0; depth < 5; depth++) {
        char service[64] = "";
        ULONG size = sizeof(service) - 1;
        if (CM_Get_DevNode_Registry_PropertyA(dev, CM_DRP_SERVICE, NULL, service, &size, 0) == CR_SUCCESS &&
            _stricmp(service, "ViGEmBus") == 0) {
            return true;
        }
        if (CM_Get_Parent(&dev, dev, 0) != CR_SUCCESS) {
            break;
        }
    }
    return false;
}

static int raw_pads(raw_pad_t *out, int max) {
    static RAWINPUTDEVICELIST list[256];   /* UI thread only */
    UINT count = SDL_arraysize(list);
    const UINT got = GetRawInputDeviceList(list, &count, sizeof(list[0]));
    int n = 0;
    for (UINT i = 0; got != (UINT) -1 && i < got && n < max; i++) {
        RID_DEVICE_INFO info = {.cbSize = sizeof(info)};
        UINT size = sizeof(info), path_len = 511;
        char path[512] = "";
        if (list[i].dwType != RIM_TYPEHID ||
            GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICEINFO, &info, &size) == (UINT) -1 ||
            info.hid.usUsagePage != 1 || (info.hid.usUsage != 4 && info.hid.usUsage != 5) ||
            GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICENAME, path, &path_len) == (UINT) -1) {
            continue;
        }
        HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        out[n].blocked = h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED;
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
        out[n].id = (pad_id_t) {(Uint16) info.hid.dwVendorId, (Uint16) info.hid.dwProductId};
        out[n].marked = strstr(path, "IG_") != NULL;
        out[n].emulated = made_by_vigem(path);
        n++;
    }
    return n;
}

/* ------------------------------------------------------------------ hidden by HidHide */

void pad_rescue_before_sdl(void) {
    raw_pad_t pads[32];
    const int n = raw_pads(pads, 32);
    int hidden = 0;
    bool stand_in = false;
    for (int i = 0; i < n; i++) {
        hidden += pads[i].blocked;
        stand_in = stand_in || (pads[i].emulated && !pads[i].blocked);
    }
    if (hidden == 0) {
        return;
    }
    if (stand_in) {
        /* DS4Windows and the like: the real controller is hidden ON PURPOSE, and Eclipse gets the stand-in. Seeing both
         * would make every press count twice. */
        commons_log_info("PadRescue", "%d controller(s) hidden by HidHide; another program's virtual controller is there, "
                         "so they stay hidden", hidden);
        return;
    }
    commons_log_info("PadRescue", "%d controller(s) hidden by HidHide and nothing in their place: asking to see them: %s",
                     hidden, pad_own_allow_self(true) ? "ok" : "FAILED");
}

/* ------------------------------------------------------------------ Xbox-type without the mark */

static bool sdl_has(pad_id_t id) {
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_JoystickGetDeviceVendor(i) == id.vendor && SDL_JoystickGetDeviceProduct(i) == id.product) {
            return true;
        }
    }
    return false;
}

void pad_rescue_after_sdl(void) {
    raw_pad_t pads[32];
    const int n = raw_pads(pads, 32);
    const raw_pad_t *lost = NULL;
    for (int i = 0; i < n; i++) {
        if (!pads[i].marked && !pads[i].blocked && !sdl_has(pads[i].id)) {
            lost = &pads[i];
        }
    }
    if (lost == NULL) {
        return;
    }
    /* DirectInput takes these only with XInput off, and then takes the XInput ones too, with both triggers on one axis.
     * So never at the cost of a controller that works. */
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        const char *path = SDL_JoystickPathForIndex(i);
        if (path != NULL && strncmp(path, "XInput#", 7) == 0) {
            commons_log_warn("PadRescue", "%04x:%04x is not listed by SDL; left alone, XInput has another controller",
                             lost->id.vendor, lost->id.product);
            return;
        }
    }
    commons_log_info("PadRescue", "%04x:%04x is not listed by SDL: trying DirectInput", lost->id.vendor, lost->id.product);
    SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
    if (!sdl_has(lost->id)) {
        commons_log_warn("PadRescue", "DirectInput does not list it either");
        SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
        SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "1");
        SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
    }
}

/* ------------------------------------------------------------------ Windows.Gaming.Input */

typedef struct wgi_t {
    IGamepadStaticsW *pads;
    IRawStaticsW *raws;
} wgi_t;

static HRESULT (WINAPI *ro_init)(RO_INIT_TYPE);
static HRESULT (WINAPI *ro_factory)(HSTRING, REFIID, void **);
static HRESULT (WINAPI *hs_ref)(PCWSTR, UINT32, HSTRING_HEADER *, HSTRING *);

/* Loaded by hand: Eclipse must still start where combase or the interface is missing. */
static bool wgi_open(wgi_t *w) {
    HMODULE dll = LoadLibraryExW(L"combase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dll == NULL) {
        return false;
    }
    ro_init = (void *) GetProcAddress(dll, "RoInitialize");
    ro_factory = (void *) GetProcAddress(dll, "RoGetActivationFactory");
    hs_ref = (void *) GetProcAddress(dll, "WindowsCreateStringReference");
    if (ro_init == NULL || ro_factory == NULL || hs_ref == NULL || FAILED(ro_init(RO_INIT_MULTITHREADED))) {
        return false;
    }
    static const WCHAR pad_name[] = L"Windows.Gaming.Input.Gamepad", raw_name[] = L"Windows.Gaming.Input.RawGameController";
    HSTRING_HEADER header;
    HSTRING name;
    if (FAILED(hs_ref(pad_name, SDL_arraysize(pad_name) - 1, &header, &name)) ||
        FAILED(ro_factory(name, &IID___x_ABI_CWindows_CGaming_CInput_CIGamepadStatics, (void **) &w->pads)) ||
        FAILED(hs_ref(raw_name, SDL_arraysize(raw_name) - 1, &header, &name)) ||
        FAILED(ro_factory(name, &IID___x_ABI_CWindows_CGaming_CInput_CIRawGameControllerStatics, (void **) &w->raws))) {
        return false;
    }
    return true;
}

static pad_id_t wgi_id(const wgi_t *w, IGamepadW *pad) {
    pad_id_t id = {0, 0};
    IGameControllerW *gc = NULL;
    IRawW *raw = NULL;
    if (SUCCEEDED(__x_ABI_CWindows_CGaming_CInput_CIGamepad_QueryInterface(
            pad, &IID___x_ABI_CWindows_CGaming_CInput_CIGameController, (void **) &gc))) {
        if (SUCCEEDED(__x_ABI_CWindows_CGaming_CInput_CIRawGameControllerStatics_FromGameController(w->raws, gc, &raw)) &&
            raw != NULL) {
            __x_ABI_CWindows_CGaming_CInput_CIRawGameController_get_HardwareVendorId(raw, &id.vendor);
            __x_ABI_CWindows_CGaming_CInput_CIRawGameController_get_HardwareProductId(raw, &id.product);
            __x_ABI_CWindows_CGaming_CInput_CIRawGameController_Release(raw);
        }
        __x_ABI_CWindows_CGaming_CInput_CIGameController_Release(gc);
    }
    return id;
}

static int wgi_list(const wgi_t *w, IGamepadW **out, int max) {
    IGamepadListW *view = NULL;
    UINT32 size = 0;
    int n = 0;
    if (FAILED(__x_ABI_CWindows_CGaming_CInput_CIGamepadStatics_get_Gamepads(w->pads, &view)) || view == NULL) {
        return 0;
    }
    __FIVectorView_1_Windows__CGaming__CInput__CGamepad_get_Size(view, &size);
    for (UINT32 i = 0; i < size && n < max; i++) {
        if (SUCCEEDED(__FIVectorView_1_Windows__CGaming__CInput__CGamepad_GetAt(view, i, &out[n])) && out[n] != NULL) {
            n++;
        }
    }
    __FIVectorView_1_Windows__CGaming__CInput__CGamepad_Release(view);
    return n;
}

/* Which of Windows' gamepads SDL has no counterpart for. Ids first; then by number, because the two name an Xbox
 * controller differently (045e:0b12 the device, 045e:02ff its XInput side): never more than Windows has over SDL. */
static void find_missing(const pad_id_t *win, int n, bool *missing) {
    pad_id_t have[64];
    int have_n = 0;
    SDL_LockJoysticks();
    for (int i = 0; i < SDL_NumJoysticks() && have_n < 64; i++) {
        const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
        bool ours = false;
        for (int s = 0; s < RESCUE_MAX; s++) {
            ours = ours || (g_slots[s].joystick != NULL && SDL_JoystickInstanceID(g_slots[s].joystick) == id);
        }
        if (!ours) {
            have[have_n++] = (pad_id_t) {SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i)};
        }
    }
    SDL_UnlockJoysticks();
    int over = n - have_n;
    bool used[64] = {false};
    for (int i = 0; i < n; i++) {
        missing[i] = true;
        for (int j = 0; j < have_n && missing[i]; j++) {
            if (!used[j] && have[j].vendor == win[i].vendor && have[j].product == win[i].product) {
                used[j] = true;
                missing[i] = false;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        if (missing[i] && over-- <= 0) {
            missing[i] = false;
        }
    }
}

static void refresh(const wgi_t *w) {
    static int rounds;
    IGamepadW *pads[WGI_MAX];
    pad_id_t ids[WGI_MAX];
    bool missing[WGI_MAX];
    const int n = wgi_list(w, pads, WGI_MAX);
    for (int i = 0; i < n; i++) {
        ids[i] = wgi_id(w, pads[i]);
    }
    SDL_LockMutex(g_lock);
    find_missing(ids, n, missing);
    int count = 0;
    for (int i = 0; i < n; i++) {
        count += missing[i];
    }
    rounds = count > 0 ? rounds + 1 : 0;
    for (int s = 0; s < RESCUE_MAX; s++) {
        bool keep = false;
        for (int i = 0; i < n && g_slots[s].pad != NULL; i++) {
            if (missing[i] && pads[i] == g_slots[s].pad) {
                keep = true;
                missing[i] = false;   /* has its slot */
            }
        }
        g_slots[s].wanted = keep;
    }
    for (int i = 0; i < n && rounds >= MISSING_ROUNDS; i++) {
        for (int s = 0; s < RESCUE_MAX && missing[i]; s++) {
            if (g_slots[s].pad == NULL && g_slots[s].joystick == NULL) {
                g_slots[s].pad = pads[i];
                __x_ABI_CWindows_CGaming_CInput_CIGamepad_AddRef(pads[i]);
                g_slots[s].id = ids[i];
                g_slots[s].wanted = true;
                missing[i] = false;
            }
        }
    }
    SDL_UnlockMutex(g_lock);
    for (int i = 0; i < n; i++) {
        __x_ABI_CWindows_CGaming_CInput_CIGamepad_Release(pads[i]);
    }
}

static const struct {
    int from;
    SDL_GameControllerButton to;
} button_map[] = {
    {0x1, SDL_CONTROLLER_BUTTON_START}, {0x2, SDL_CONTROLLER_BUTTON_BACK},
    {0x4, SDL_CONTROLLER_BUTTON_A}, {0x8, SDL_CONTROLLER_BUTTON_B},
    {0x10, SDL_CONTROLLER_BUTTON_X}, {0x20, SDL_CONTROLLER_BUTTON_Y},
    {0x40, SDL_CONTROLLER_BUTTON_DPAD_UP}, {0x80, SDL_CONTROLLER_BUTTON_DPAD_DOWN},
    {0x100, SDL_CONTROLLER_BUTTON_DPAD_LEFT}, {0x200, SDL_CONTROLLER_BUTTON_DPAD_RIGHT},
    {0x400, SDL_CONTROLLER_BUTTON_LEFTSHOULDER}, {0x800, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER},
    {0x1000, SDL_CONTROLLER_BUTTON_LEFTSTICK}, {0x2000, SDL_CONTROLLER_BUTTON_RIGHTSTICK},
    {0x4000, SDL_CONTROLLER_BUTTON_PADDLE1}, {0x8000, SDL_CONTROLLER_BUTTON_PADDLE2},
    {0x10000, SDL_CONTROLLER_BUTTON_PADDLE3}, {0x20000, SDL_CONTROLLER_BUTTON_PADDLE4},
};

static Sint16 axis16(double v) {
    const double scaled = v * 32767.0;
    return (Sint16) (scaled > 32767.0 ? 32767.0 : scaled < -32767.0 ? -32767.0 : scaled);
}

/* Watcher thread, g_lock held. */
static void feed(rescue_t *slot) {
    reading_t r;
    if (slot->joystick == NULL || slot->pad == NULL ||
        FAILED(__x_ABI_CWindows_CGaming_CInput_CIGamepad_GetCurrentReading(slot->pad, &r))) {
        return;
    }
    SDL_Joystick *joy = slot->joystick;
    for (size_t i = 0; i < SDL_arraysize(button_map); i++) {
        SDL_JoystickSetVirtualButton(joy, button_map[i].to, ((int) r.Buttons & button_map[i].from) ? SDL_PRESSED : SDL_RELEASED);
    }
    SDL_JoystickSetVirtualAxis(joy, SDL_CONTROLLER_AXIS_LEFTX, axis16(r.LeftThumbstickX));
    SDL_JoystickSetVirtualAxis(joy, SDL_CONTROLLER_AXIS_LEFTY, axis16(-r.LeftThumbstickY));
    SDL_JoystickSetVirtualAxis(joy, SDL_CONTROLLER_AXIS_RIGHTX, axis16(r.RightThumbstickX));
    SDL_JoystickSetVirtualAxis(joy, SDL_CONTROLLER_AXIS_RIGHTY, axis16(-r.RightThumbstickY));
    SDL_JoystickSetVirtualAxis(joy, SDL_CONTROLLER_AXIS_TRIGGERLEFT, axis16(r.LeftTrigger * 2.0 - 1.0));
    SDL_JoystickSetVirtualAxis(joy, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, axis16(r.RightTrigger * 2.0 - 1.0));
    const int rumble = SDL_AtomicGet(&slot->rumble);
    if (rumble != slot->rumble_sent) {
        const vibration_t v = {.LeftMotor = ((unsigned) rumble >> 16) / 65535.0, .RightMotor = (rumble & 0xFFFF) / 65535.0};
        __x_ABI_CWindows_CGaming_CInput_CIGamepad_put_Vibration(slot->pad, v);
        slot->rumble_sent = rumble;
    }
}

/* ------------------------------------------------------------------ plugged in, not switched on */

/* {05f5cfe2-4733-4950-a6bb-07aad01a3a84} XboxComposite: Xbox One and Series controllers. The device behind one appears
 * under it only once the controller is on: measured with a Series controller left plugged in over a restart. */
static const GUID xbox_class = {0x05f5cfe2, 0x4733, 0x4950, {0xa6, 0xbb, 0x07, 0xaa, 0xd0, 0x1a, 0x3a, 0x84}};

static bool find_asleep(void) {
    HDEVINFO set = SetupDiGetClassDevsW(&xbox_class, NULL, NULL, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) {
        return false;
    }
    int asleep = 0, awake = 0;
    SP_DEVINFO_DATA dev = {.cbSize = sizeof(dev)};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); i++) {
        ULONG status = 0, problem = 0;
        DEVINST child;
        WCHAR id[256] = L"";
        /* The wireless adapter is of this class too and has no child while no controller is linked to it. */
        if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) != CR_SUCCESS || !(status & DN_STARTED) ||
            CM_Get_Device_IDW(dev.DevInst, id, 255, 0) != CR_SUCCESS || wcsstr(id, L"PID_02E6") != NULL ||
            wcsstr(id, L"PID_02FE") != NULL || wcsstr(id, L"PID_091E") != NULL) {
            continue;
        }
        if (CM_Get_Child(&child, dev.DevInst, 0) == CR_SUCCESS) {
            awake++;
        } else {
            asleep++;
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return asleep > 0 && awake == 0;
}

bool pad_rescue_asleep(void) {
    if (SDL_AtomicGet(&g_asleep) != 2) {
        return false;
    }
    /* Someone playing with another Xbox controller does not need telling. */
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        const SDL_GameControllerType type = SDL_GameControllerTypeForIndex(i);
        if (type == SDL_CONTROLLER_TYPE_XBOX360 || type == SDL_CONTROLLER_TYPE_XBOXONE) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ the watcher and the pump */

static int SDLCALL watcher_main(void *data) {
    (void) data;
    wgi_t w = {NULL, NULL};
    /* Started from Steam, SDL is told to leave out the real controllers Steam stands in for: so must this. */
    const bool wgi = (SDL_getenv("SDL_GAMECONTROLLER_IGNORE_DEVICES") == NULL || SDL_getenv("ECLIPSE_PAD_RESCUE") != NULL) &&
                     wgi_open(&w);
    if (!wgi) {
        commons_log_info("PadRescue", "Windows.Gaming.Input is not used");
    }
    Uint32 last_list = 0, last_asleep = 0;
    while (!SDL_AtomicGet(&g_stop)) {
        const Uint32 now = SDL_GetTicks();
        if (wgi && now - last_list >= LIST_INTERVAL_MS) {
            refresh(&w);
            last_list = now;
        }
        if (now - last_asleep >= ASLEEP_INTERVAL_MS) {
            /* Twice in a row, so one that is just starting is not called asleep. */
            const bool asleep = find_asleep();
            const int before = SDL_AtomicGet(&g_asleep);
            SDL_AtomicSet(&g_asleep, !asleep ? 0 : before < 2 ? before + 1 : 2);
            if (asleep && before == 1) {
                commons_log_warn("PadRescue", "an Xbox controller is plugged in but not switched on: press its Xbox button");
            }
            last_asleep = now;
        }
        bool feeding = false;
        SDL_LockMutex(g_lock);
        for (int s = 0; s < RESCUE_MAX; s++) {
            feed(&g_slots[s]);
            feeding = feeding || g_slots[s].joystick != NULL;
            if (!g_slots[s].wanted && g_slots[s].joystick == NULL && g_slots[s].pad != NULL) {
                __x_ABI_CWindows_CGaming_CInput_CIGamepad_Release(g_slots[s].pad);
                g_slots[s].pad = NULL;
            }
        }
        SDL_UnlockMutex(g_lock);
        SDL_Delay(feeding ? READ_INTERVAL_MS : 100);
    }
    return 0;
}

static int SDLCALL virtual_rumble(void *userdata, Uint16 low, Uint16 high) {
    SDL_AtomicSet(&((rescue_t *) userdata)->rumble, (int) (((unsigned) low << 16) | high));
    return 0;
}

static void attach(rescue_t *slot) {
    SDL_VirtualJoystickDesc desc;
    SDL_zero(desc);
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    desc.vendor_id = slot->id.vendor;
    desc.product_id = slot->id.product;
    desc.axis_mask = (1u << SDL_CONTROLLER_AXIS_MAX) - 1;
    /* All of them, also those Windows does not report (Guide): SDL numbers a virtual controller's buttons by counting the
     * ones in this mask, so a gap moves every button after it (left shoulder came out as right, 2026-12-29). */
    desc.button_mask = (1u << SDL_CONTROLLER_BUTTON_MAX) - 1;
    desc.name = slot->id.vendor == 0x045e ? "Xbox Controller" : "Game Controller";
    desc.userdata = slot;
    desc.Rumble = virtual_rumble;
    const int index = SDL_JoystickAttachVirtualEx(&desc);
    SDL_Joystick *joy = index >= 0 ? SDL_JoystickOpen(index) : NULL;
    if (joy == NULL) {
        commons_log_warn("PadRescue", "%04x:%04x: no virtual controller: %s", slot->id.vendor, slot->id.product, SDL_GetError());
        if (index >= 0) {
            SDL_JoystickDetachVirtual(index);
        }
        slot->wanted = false;
        return;
    }
    SDL_JoystickSetVirtualAxis(joy, SDL_CONTROLLER_AXIS_TRIGGERLEFT, -32768);
    SDL_JoystickSetVirtualAxis(joy, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, -32768);
    SDL_AtomicSet(&slot->rumble, 0);
    slot->rumble_sent = 0;
    slot->joystick = joy;
    commons_log_info("PadRescue", "%04x:%04x: SDL does not list it, Windows does: read from Windows.Gaming.Input",
                     slot->id.vendor, slot->id.product);
}

static void detach(rescue_t *slot) {
    const SDL_JoystickID id = SDL_JoystickInstanceID(slot->joystick);
    SDL_JoystickClose(slot->joystick);
    slot->joystick = NULL;
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_JoystickGetDeviceInstanceID(i) == id) {
            SDL_JoystickDetachVirtual(i);
            break;
        }
    }
    commons_log_info("PadRescue", "%04x:%04x: gone, or SDL lists it now", slot->id.vendor, slot->id.product);
}

void pad_rescue_start(void) {
    if (g_thread != NULL) {
        return;
    }
    if (g_lock == NULL) {
        g_lock = SDL_CreateMutex();
    }
    SDL_AtomicSet(&g_stop, 0);
    SDL_AtomicSet(&g_asleep, 0);
    g_thread = SDL_CreateThread(watcher_main, "PadRescue", NULL);
}

void pad_rescue_pump(void) {
    /* Never wait on the UI thread; a skipped loop attaches a moment later. */
    if (g_thread == NULL || SDL_TryLockMutex(g_lock) != 0) {
        return;
    }
    for (int s = 0; s < RESCUE_MAX; s++) {
        if (g_slots[s].wanted && g_slots[s].joystick == NULL) {
            attach(&g_slots[s]);
        } else if (!g_slots[s].wanted && g_slots[s].joystick != NULL) {
            detach(&g_slots[s]);
        }
    }
    SDL_UnlockMutex(g_lock);
}

void pad_rescue_stop(void) {
    if (g_thread != NULL) {
        SDL_AtomicSet(&g_stop, 1);
        SDL_WaitThread(g_thread, NULL);
        g_thread = NULL;
        for (int s = 0; s < RESCUE_MAX; s++) {
            if (g_slots[s].joystick != NULL) {
                detach(&g_slots[s]);
            }
            if (g_slots[s].pad != NULL) {
                __x_ABI_CWindows_CGaming_CInput_CIGamepad_Release(g_slots[s].pad);
                g_slots[s].pad = NULL;
            }
            g_slots[s].wanted = false;
        }
    }
    pad_own_allow_self(false);
}
