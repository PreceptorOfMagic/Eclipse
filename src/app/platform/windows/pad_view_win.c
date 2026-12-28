/*
 * The game controllers WINDOWS has, for the diagnostic report -- beside the ones SDL lists there.
 *
 * SDL finds Xbox controllers through raw input and, while that is on, never through XInput; a controller it cannot
 * open is dropped without a word (SDL 2.32.10, SDL_rawinputjoystick.c RAWINPUT_AddDevice). So a user's log that lists
 * only the other controller (2026-12-24) could not say whether Windows had the Xbox one at all. This can: the driver's
 * own state, the XInput slots, and whether each controller opens. Read only; it runs no driver and sends no input.
 */
#include "pad_view_win.h"

#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <xinput.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef struct text_t {
    char *buf;
    size_t len, used;
} text_t;

static void add(text_t *t, const char *fmt, ...) {
    if (t->used + 1 >= t->len) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(t->buf + t->used, t->len - t->used, fmt, ap);
    va_end(ap);
    if (n > 0) {
        t->used = t->used + (size_t) n < t->len ? t->used + (size_t) n : t->len - 1;
    }
}

static void add_xinput(text_t *t) {
    typedef DWORD (WINAPI *get_caps_fn)(DWORD, DWORD, XINPUT_CAPABILITIES *);
    HMODULE dll = LoadLibraryExW(L"xinput1_4.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    get_caps_fn get_caps = dll != NULL ? (get_caps_fn) (void *) GetProcAddress(dll, "XInputGetCapabilities") : NULL;
    if (get_caps == NULL) {
        add(t, "Windows XInput: not available\n");
    } else {
        add(t, "Windows XInput slots:");
        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
            XINPUT_CAPABILITIES caps;
            const DWORD rc = get_caps(i, 0, &caps);
            if (rc == ERROR_SUCCESS) {
                add(t, " %lu=controller (subtype %u)", i + 1, caps.SubType);
            } else if (rc == ERROR_DEVICE_NOT_CONNECTED) {
                add(t, " %lu=empty", i + 1);
            } else {
                add(t, " %lu=error %lu", i + 1, rc);
            }
        }
        add(t, "\n");
    }
    if (dll != NULL) {
        FreeLibrary(dll);
    }
}

/* Game pads and joysticks as raw input lists them, and whether this process may open each: what SDL needs. */
static void add_raw_input(text_t *t) {
    static RAWINPUTDEVICELIST list[256];
    UINT count = sizeof(list) / sizeof(list[0]);
    const UINT got = GetRawInputDeviceList(list, &count, sizeof(list[0]));
    if (got == (UINT) -1) {
        add(t, "Windows raw input: list failed (%lu)\n", GetLastError());
        return;
    }
    int pads = 0;
    for (UINT i = 0; i < got; i++) {
        RID_DEVICE_INFO info = {.cbSize = sizeof(info)};
        UINT size = sizeof(info);
        if (list[i].dwType != RIM_TYPEHID ||
            GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &size) == (UINT) -1 ||
            info.hid.usUsagePage != 1 || (info.hid.usUsage != 4 && info.hid.usUsage != 5 && info.hid.usUsage != 8)) {
            continue;
        }
        WCHAR path[512] = L"";
        size = sizeof(path) / sizeof(path[0]) - 1;
        GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, path, &size);
        HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        const DWORD err = h != INVALID_HANDLE_VALUE ? 0 : GetLastError();
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
        add(t, "Windows raw input controller %d: %04lx:%04lx%s, ", ++pads, info.hid.dwVendorId, info.hid.dwProductId,
            wcsstr(path, L"IG_") != NULL ? " (XInput type)" : "");
        if (err == 0) {
            add(t, "opens\n");
        } else {
            add(t, "CANNOT BE OPENED (error %lu)\n", err);
        }
    }
    if (pads == 0) {
        add(t, "Windows raw input controllers: none\n");
    }
}

/* The Xbox controllers' own devices in Device Manager: present at all, on which driver, with a problem or not. */
static void add_xbox_devices(text_t *t) {
    HDEVINFO set = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) {
        return;
    }
    int found = 0;
    SP_DEVINFO_DATA dev = {.cbSize = sizeof(dev)};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); i++) {
        char cls[64] = "", name[128] = "", service[64] = "";
        SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_CLASS, NULL, (BYTE *) cls, sizeof(cls) - 1, NULL);
        if (_stricmp(cls, "XnaComposite") != 0 && _stricmp(cls, "XboxComposite") != 0) {
            continue;
        }
        SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_DEVICEDESC, NULL, (BYTE *) name, sizeof(name) - 1, NULL);
        SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_SERVICE, NULL, (BYTE *) service, sizeof(service) - 1, NULL);
        ULONG status = 0, problem = 0;
        const bool known = CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) == CR_SUCCESS;
        add(t, "Windows Xbox device %d: %s, driver %s, ", ++found, name, service[0] ? service : "none");
        if (known && (status & DN_HAS_PROBLEM)) {
            add(t, "PROBLEM %lu\n", problem);
        } else {
            add(t, "%s\n", known && (status & DN_STARTED) ? "working" : "not started");
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    if (found == 0) {
        add(t, "Windows Xbox devices: none\n");
    }
}

void pad_view_describe(char *buf, size_t len) {
    if (buf == NULL || len == 0) {
        return;
    }
    buf[0] = '\0';
    text_t t = {.buf = buf, .len = len, .used = 0};
    add_xinput(&t);
    add_raw_input(&t);
    add_xbox_devices(&t);
    HANDLE hh = CreateFileW(L"\\\\.\\HidHide", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, 0, NULL);
    /* Any answer but "no such file" means the driver is there. */
    const bool hidhide = hh != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_NOT_FOUND;
    if (hh != INVALID_HANDLE_VALUE) {
        CloseHandle(hh);
    }
    add(&t, "HidHide (hides controllers from programs): %s\n", hidhide ? "installed" : "not installed");
}
