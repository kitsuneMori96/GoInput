// GoInput Surface Go injector shim. Decodes GoInput Input payloads (8-byte events) and feeds
// them to SendInput in one batch. Tracks pressed keys/buttons so a Leave, Bye or disconnect can
// always release everything. Keeps no threads and no heap: every call is bounded and stack-only.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <stdint.h>
#include <string.h>

#ifndef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((DPI_AWARENESS_CONTEXT)-4)
#endif

// Wire constants (must match protocol/wire.blood).
enum {
    GI_EV_KEY_DOWN = 1,
    GI_EV_KEY_UP = 2,
    GI_EV_MOUSE_ABS = 3,
    GI_EV_MOUSE_REL = 4,
    GI_EV_BUTTON_DOWN = 5,
    GI_EV_BUTTON_UP = 6,
    GI_EV_WHEEL = 7,
    GI_EV_HEARTBEAT = 8,
};

enum {
    GI_KEY_EXTENDED = 1,
    GI_WHEEL_HORIZONTAL = 1,
};

enum {
    GI_BTN_LEFT = 1,
    GI_BTN_RIGHT = 2,
    GI_BTN_MIDDLE = 3,
    GI_BTN_X1 = 4,
    GI_BTN_X2 = 5,
};

enum {
    GI_INJECT_OK = 0,
    GI_INJECT_LEAVE = 1,
    GI_INJECT_BAD = -2,
    GI_INJECT_NOT_FOCUSED = -3,
    GI_INJECT_SEND_FAILED = -4,
};

#define GI_MAX_EVENTS 256
#define GI_KEY_SLOTS 512
#define GI_BTN_SLOTS 6
#define GI_RELEASE_INPUTS (GI_KEY_SLOTS + GI_BTN_SLOTS + 4)

static int g_focused = 0;
static uint8_t g_keys[GI_KEY_SLOTS];
static uint8_t g_buttons[GI_BTN_SLOTS];

// MSI pointer speed (SPI_GETMOUSESPEED / MouseSensitivity 1..20). 0 = do not touch Go's setting.
// Applied only while focused and restored on unfocus, in memory (fWinIni = 0, no registry write),
// so Go's own touchpad/pointer setup stays intact when the cursor is back on the MSI screen.
static int g_pref_speed = 0;
static int g_orig_speed = 0;
static int g_speed_applied = 0;

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void ensure_dpi_aware(void) {
    static int done = 0;
    if (done) {
        return;
    }
    done = 1;
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDPIAware();
    }
}

// Build the INPUT for a button id; returns 0 for an unknown id.
static int button_input(uint8_t button, int down, INPUT *in) {
    memset(in, 0, sizeof(*in));
    in->type = INPUT_MOUSE;
    switch (button) {
        case GI_BTN_LEFT:
            in->mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            return 1;
        case GI_BTN_RIGHT:
            in->mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            return 1;
        case GI_BTN_MIDDLE:
            in->mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            return 1;
        case GI_BTN_X1:
        case GI_BTN_X2:
            in->mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            in->mi.mouseData = (button == GI_BTN_X1) ? XBUTTON1 : XBUTTON2;
            return 1;
        default:
            return 0;
    }
}

static void release_all(void) {
    INPUT in[GI_RELEASE_INPUTS];
    UINT count = 0;

    for (int i = 0; i < GI_KEY_SLOTS; i++) {
        if (!g_keys[i]) {
            continue;
        }
        g_keys[i] = 0;
        INPUT *k = &in[count++];
        memset(k, 0, sizeof(*k));
        k->type = INPUT_KEYBOARD;
        k->ki.wVk = 0;
        k->ki.wScan = (WORD)(i & 0xFF);
        k->ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
        if (i & 0x100) {
            k->ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        }
    }
    for (int b = 1; b < GI_BTN_SLOTS; b++) {
        if (!g_buttons[b]) {
            continue;
        }
        g_buttons[b] = 0;
        if (button_input((uint8_t)b, 0, &in[count])) {
            count++;
        }
    }
    if (count > 0) {
        SendInput(count, in, sizeof(INPUT));
    }
}



// Fills out[0..3] = width, height, dpi, session. Returns 1 when this process runs in the
// active console session (SendInput reaches the interactive desktop), 0 otherwise.
int32_t gi_agent_screen(uint32_t *out) {
    if (out == NULL) {
        return 0;
    }
    ensure_dpi_aware();
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    DWORD active = WTSGetActiveConsoleSessionId();
    UINT dpi = 96;
    dpi = GetDpiForSystem();
    if (dpi == 0) {
        dpi = 96;
    }
    out[0] = (uint32_t)GetSystemMetrics(SM_CXSCREEN);
    out[1] = (uint32_t)GetSystemMetrics(SM_CYSCREEN);
    out[2] = (uint32_t)dpi;
    out[3] = (uint32_t)session;
    return (active != 0xFFFFFFFFu && session == active) ? 1 : 0;
}

// Current cursor y in physical pixels (for building the Leave payload).
uint32_t gi_agent_cursor_y(void) {
    POINT pt;
    if (!GetCursorPos(&pt) || pt.y < 0) {
        return 0u;
    }
    return (uint32_t)pt.y;
}

// Remember the MSI pointer speed sent in Hello; 0 clears it. Takes effect on the next focus.
int32_t gi_agent_set_pointer_speed(int32_t speed) {
    g_pref_speed = (speed >= 1 && speed <= 20) ? (int)speed : 0;
    return 0;
}

static void apply_pointer_speed(void) {
    if (g_speed_applied || g_pref_speed <= 0) {
        return;
    }
    int current = 0;
    if (!SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &current, 0)) {
        return;
    }
    g_orig_speed = current;
    g_speed_applied = 1;
    if (current != g_pref_speed) {
        SystemParametersInfoW(SPI_SETMOUSESPEED, 0, (PVOID)(intptr_t)g_pref_speed, 0);
    }
}

static void restore_pointer_speed(void) {
    if (!g_speed_applied) {
        return;
    }
    SystemParametersInfoW(SPI_SETMOUSESPEED, 0, (PVOID)(intptr_t)g_orig_speed, 0);
    g_speed_applied = 0;
}

// Current effective pointer speed (SPI_GETMOUSESPEED); used only for the optional --log line.
int32_t gi_agent_pointer_speed(void) {
    int speed = 0;
    if (!SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0)) {
        return 0;
    }
    return (int32_t)speed;
}

// Move the Go cursor to the normalized point and begin accepting input.
int32_t gi_agent_focus(uint32_t nx, uint32_t ny) {
    ensure_dpi_aware();
    release_all();
    int w = GetSystemMetrics(SM_CXSCREEN);
    int h = GetSystemMetrics(SM_CYSCREEN);
    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }
    uint32_t x = nx;
    uint32_t y = ny;
    if (x > 65535u) {
        x = 65535u;
    }
    if (y > 65535u) {
        y = 65535u;
    }
    int px = (int)(((uint64_t)x * (uint64_t)(w - 1)) / 65535u);
    int py = (int)(((uint64_t)y * (uint64_t)(h - 1)) / 65535u);
    apply_pointer_speed();
    SetCursorPos(px, py);
    g_focused = 1;
    return 0;
}

// Stop accepting input, release every key/button and park the Go cursor in the bottom-right
// corner so it does not linger on the left edge after leaving back to the MSI screen. When focus
// is entered again, gi_agent_focus immediately places it at the left edge anyway.
int32_t gi_agent_unfocus(void) {
    g_focused = 0;
    release_all();
    restore_pointer_speed();
    ensure_dpi_aware();
    int w = GetSystemMetrics(SM_CXSCREEN);
    int h = GetSystemMetrics(SM_CYSCREEN);
    if (w > 0 && h > 0) {
        SetCursorPos(w - 1, h - 1);
    }
    return 0;
}

// Decode and inject one Input payload (one SendInput per batch). Returns GI_INJECT_LEAVE when the batch moved the cursor
// left to the left edge (Go is right of the MSI; the caller answers with a Leave frame and calls
// gi_agent_unfocus).
int32_t gi_agent_inject(const uint8_t *payload, size_t len) {
    if (!g_focused) {
        return GI_INJECT_NOT_FOCUSED;
    }
    if (len % 8u != 0u) {
        return GI_INJECT_BAD;
    }
    size_t count = len / 8u;
    if (count > GI_MAX_EVENTS) {
        return GI_INJECT_BAD;
    }
    if (count == 0u) {
        return GI_INJECT_OK;
    }

    INPUT in[GI_MAX_EVENTS];
    UINT used = 0;
    int leftward = 0;

    for (size_t i = 0; i < count; i++) {
        const uint8_t *ev = payload + i * 8u;
        uint8_t kind = ev[0];
        uint8_t flags = ev[1];
        uint16_t a = rd_u16(ev + 2);
        uint16_t b = rd_u16(ev + 4);
        INPUT *inp = &in[used];

        switch (kind) {
            case GI_EV_KEY_DOWN:
            case GI_EV_KEY_UP: {
                int up = (kind == GI_EV_KEY_UP);
                uint8_t scan = (uint8_t)(a & 0xFF);
                int ext = (flags & GI_KEY_EXTENDED) != 0;
                g_keys[(int)scan | (ext ? 0x100 : 0)] = up ? 0 : 1;
                memset(inp, 0, sizeof(*inp));
                inp->type = INPUT_KEYBOARD;
                inp->ki.wVk = 0;
                inp->ki.wScan = scan;
                inp->ki.dwFlags = KEYEVENTF_SCANCODE | (ext ? KEYEVENTF_EXTENDEDKEY : 0) | (up ? KEYEVENTF_KEYUP : 0);
                used++;
                break;
            }
            case GI_EV_MOUSE_ABS: {
                memset(inp, 0, sizeof(*inp));
                inp->type = INPUT_MOUSE;
                inp->mi.dx = (LONG)a;
                inp->mi.dy = (LONG)b;
                inp->mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
                used++;
                if (a == 0u) {
                    leftward = 1;
                }
                break;
            }
            case GI_EV_MOUSE_REL: {
                int16_t dx = (int16_t)a;
                int16_t dy = (int16_t)b;
                memset(inp, 0, sizeof(*inp));
                inp->type = INPUT_MOUSE;
                inp->mi.dx = (LONG)dx;
                inp->mi.dy = (LONG)dy;
                inp->mi.dwFlags = MOUSEEVENTF_MOVE;
                used++;
                if (dx < 0) {
                    leftward = 1;
                }
                break;
            }
            case GI_EV_BUTTON_DOWN:
            case GI_EV_BUTTON_UP: {
                uint8_t button = (uint8_t)(a & 0xFF);
                int down = (kind == GI_EV_BUTTON_DOWN);
                if (button <= 0u || button >= GI_BTN_SLOTS) {
                    return GI_INJECT_BAD;
                }
                g_buttons[button] = down ? 1 : 0;
                if (!button_input(button, down, inp)) {
                    return GI_INJECT_BAD;
                }
                used++;
                break;
            }
            case GI_EV_WHEEL: {
                // INPUT.mi.mouseData for MOUSEEVENTF_WHEEL/HWHEEL takes the signed delta directly
                // (120 = one notch), unlike WM_MOUSEWHEEL wParam which packs it in the high word.
                int16_t delta = (int16_t)a;
                memset(inp, 0, sizeof(*inp));
                inp->type = INPUT_MOUSE;
                inp->mi.mouseData = (uint32_t)(int32_t)delta;
                inp->mi.dwFlags = (flags & GI_WHEEL_HORIZONTAL) ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL;
                used++;
                break;
            }
            case GI_EV_HEARTBEAT:
                break;
            default:
                return GI_INJECT_BAD;
        }
    }

    if (used == 0u) {
        return GI_INJECT_OK;
    }
    UINT sent = SendInput(used, in, sizeof(INPUT));
    if (sent != used) {
        return GI_INJECT_SEND_FAILED;
    }
    if (leftward) {
        POINT pt;
        if (GetCursorPos(&pt) && pt.x <= 0) {
            return GI_INJECT_LEAVE;
        }
    }
    return GI_INJECT_OK;
}
