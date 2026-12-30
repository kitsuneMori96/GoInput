// GoInput MSI capture shim. A dedicated hook thread installs WH_KEYBOARD_LL + WH_MOUSE_LL and
// registers raw mouse input on a hidden window. Events are folded into the 64-bit wire layout
// and queued in a single-producer/single-consumer ring for the Blood main loop.
//
// Mode LOCAL: keyboard/buttons pass through untouched; raw mouse deltas only check whether the
// cursor is sitting on the right edge and being pushed rightward (Go is right of the MSI screen).
// Mode GO: keyboard, buttons and wheel are swallowed and queued; raw mouse deltas are queued as
// relative moves and the MSI cursor stays parked in place.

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
#include <timeapi.h>
#include <stdint.h>
#include <string.h>

#ifndef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((DPI_AWARENESS_CONTEXT)-4)
#endif

// Wire constants (must match protocol/wire.blood).
enum {
    GI_EV_KEY_DOWN = 1,
    GI_EV_KEY_UP = 2,
    GI_EV_MOUSE_REL = 4,
    GI_EV_BUTTON_DOWN = 5,
    GI_EV_BUTTON_UP = 6,
    GI_EV_WHEEL = 7,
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

// Events only the shim emits; consumed by sender/main.blood.
enum {
    GI_RAW_EDGE_ENTER = 0xF0,
    GI_RAW_FORCE_LOCAL = 0xF1,
};

// Console commands typed into the sender's stdin (must match sender/win.blood CMD_*).
enum {
    GI_CMD_NONE = 0,
    GI_CMD_TOGGLE = 1,
    GI_CMD_PAUSE = 2,
    GI_CMD_RESUME = 3,
    GI_CMD_STATUS = 4,
    GI_CMD_QUIT = 5,
    GI_CMD_HELP = 6,
};

#define GI_RING_CAP 8192u
#define GI_RING_MASK (GI_RING_CAP - 1u)

static volatile LONG g_head = 0;
static volatile LONG g_tail = 0;
static uint64_t g_ring[GI_RING_CAP];
static volatile LONG g_mode = 0; // 0 = LOCAL, 1 = GO

static HANDLE g_thread = NULL;
static HANDLE g_ready = NULL;
static DWORD g_tid = 0;
static HHOOK g_keyboard_hook = NULL;
static HHOOK g_mouse_hook = NULL;
static HWND g_sink = NULL;
static int g_screen_w = 0;
static int g_screen_h = 0;
static int g_hotkey_down = 0;
static int g_abs_valid = 0;
static int g_abs_x = 0;
static int g_abs_y = 0;

// Interactive console commands. The reader thread only reads stdin and parses whole lines; the
// Blood main loop polls the queue, so commands work both in a session and while reconnecting.
#define GI_CMD_CAP 16u
#define GI_CMD_MASK (GI_CMD_CAP - 1u)
static volatile LONG g_cmd_head = 0;
static volatile LONG g_cmd_tail = 0;
static uint8_t g_cmd_ring[GI_CMD_CAP];
static HANDLE g_cmd_thread = NULL;

static uint64_t pack_ev(uint32_t kind, uint32_t flags, uint32_t a, uint32_t b, uint32_t r) {
    return (uint64_t)(kind & 0xFFu)
        | ((uint64_t)(flags & 0xFFu) << 8)
        | ((uint64_t)(a & 0xFFFFu) << 16)
        | ((uint64_t)(b & 0xFFFFu) << 32)
        | ((uint64_t)(r & 0xFFFFu) << 48);
}

static void push_ev(uint64_t v) {
    LONG tail = g_tail;
    LONG next = (tail + 1) & (LONG)GI_RING_MASK;
    if (next == g_head) {
        return; // full: drop the newest event rather than overwrite
    }
    g_ring[tail] = v;
    MemoryBarrier();
    g_tail = next;
}

static int mode_is_go(void) {
    return InterlockedCompareExchange(&g_mode, 0, 0) == 1;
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
    g_screen_w = GetSystemMetrics(SM_CXSCREEN);
    g_screen_h = GetSystemMetrics(SM_CYSCREEN);
}

static int16_t clamp_i16(int v) {
    if (v > 32767) {
        return (int16_t)32767;
    }
    if (v < -32768) {
        return (int16_t)-32768;
    }
    return (int16_t)v;
}

static void handle_raw_mouse(const RAWMOUSE *m) {
    int dx = 0;
    int dy = 0;

    if (m->usFlags & MOUSE_MOVE_ABSOLUTE) {
        int px;
        int py;
        if (m->usFlags & MOUSE_VIRTUAL_DESKTOP) {
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
            int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
            px = vx + (int)(((int64_t)m->lLastX * (int64_t)(vw > 1 ? vw - 1 : 1)) / 65535);
            py = vy + (int)(((int64_t)m->lLastY * (int64_t)(vh > 1 ? vh - 1 : 1)) / 65535);
        } else {
            px = (int)(((int64_t)m->lLastX * (int64_t)(g_screen_w > 1 ? g_screen_w - 1 : 1)) / 65535);
            py = (int)(((int64_t)m->lLastY * (int64_t)(g_screen_h > 1 ? g_screen_h - 1 : 1)) / 65535);
        }
        if (!g_abs_valid) {
            g_abs_x = px;
            g_abs_y = py;
            g_abs_valid = 1;
            return;
        }
        dx = px - g_abs_x;
        dy = py - g_abs_y;
        g_abs_x = px;
        g_abs_y = py;
    } else {
        g_abs_valid = 0;
        dx = (int)m->lLastX;
        dy = (int)m->lLastY;
    }

    if (dx == 0 && dy == 0) {
        return;
    }

    if (mode_is_go()) {
        int16_t cx = clamp_i16(dx);
        int16_t cy = clamp_i16(dy);
        push_ev(pack_ev(GI_EV_MOUSE_REL, 0, (uint16_t)cx, (uint16_t)cy, 0));
        return;
    }

    // LOCAL: only a rightward push while the cursor sits on the right edge enters Go
    // (Go is the screen to the right of the MSI). The event carries the cursor's y.
    if (dx > 0 && g_screen_w > 0) {
        POINT pt;
        if (GetCursorPos(&pt) && pt.x >= g_screen_w - 1) {
            int y = pt.y;
            if (y < 0) {
                y = 0;
            }
            push_ev(pack_ev(GI_RAW_EDGE_ENTER, 0, (uint32_t)(uint16_t)y, 0, 0));
        }
    }
}

static LRESULT CALLBACK sink_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INPUT) {
        RAWINPUT ri;
        UINT size = (UINT)sizeof(ri);
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &size, (UINT)sizeof(RAWINPUTHEADER)) != (UINT)-1
            && ri.header.dwType == RIM_TYPEMOUSE) {
            handle_raw_mouse(&ri.data.mouse);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK keyboard_proc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
        if ((k->flags & (LLKHF_INJECTED | LLKHF_LOWER_IL_INJECTED)) == 0) {
            int down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            int up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
            if (k->vkCode == VK_F9 && (down || up)) {
                if (down) {
                    int ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                    int alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                    if (ctrl && alt) {
                        g_hotkey_down = 1;
                        push_ev(pack_ev(GI_RAW_FORCE_LOCAL, 0, 0, 0, 0));
                        return 1;
                    }
                } else if (g_hotkey_down) {
                    g_hotkey_down = 0;
                    return 1;
                }
            }
            if (mode_is_go() && (down || up)) {
                uint32_t scan = (uint32_t)(k->scanCode & 0xFF);
                uint32_t ext = (k->flags & LLKHF_EXTENDED) ? GI_KEY_EXTENDED : 0;
                push_ev(pack_ev(down ? GI_EV_KEY_DOWN : GI_EV_KEY_UP, ext, scan, 0, 0));
                return 1;
            }
        } else if (mode_is_go()) {
            return 1;
        }
    }
    return CallNextHookEx(NULL, nCode, wp, lp);
}

static LRESULT CALLBACK mouse_proc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION) {
        const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)lp;
        if ((m->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0) {
            return mode_is_go() ? 1 : CallNextHookEx(NULL, nCode, wp, lp);
        }
        int go = mode_is_go();
        switch (wp) {
            case WM_MOUSEMOVE:
                if (go) {
                    return 1;
                }
                break;
            case WM_LBUTTONDOWN:
            case WM_LBUTTONUP:
            case WM_RBUTTONDOWN:
            case WM_RBUTTONUP:
            case WM_MBUTTONDOWN:
            case WM_MBUTTONUP: {
                if (!go) {
                    break;
                }
                int down = (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN || wp == WM_MBUTTONDOWN);
                uint32_t button = (wp == WM_LBUTTONDOWN || wp == WM_LBUTTONUP) ? GI_BTN_LEFT
                    : (wp == WM_RBUTTONDOWN || wp == WM_RBUTTONUP) ? GI_BTN_RIGHT
                    : GI_BTN_MIDDLE;
                push_ev(pack_ev(down ? GI_EV_BUTTON_DOWN : GI_EV_BUTTON_UP, 0, button, 0, 0));
                return 1;
            }
            case WM_XBUTTONDOWN:
            case WM_XBUTTONUP: {
                if (!go) {
                    break;
                }
                int down = (wp == WM_XBUTTONDOWN);
                uint32_t button = (HIWORD(m->mouseData) == XBUTTON1) ? GI_BTN_X1 : GI_BTN_X2;
                push_ev(pack_ev(down ? GI_EV_BUTTON_DOWN : GI_EV_BUTTON_UP, 0, button, 0, 0));
                return 1;
            }
            case WM_MOUSEWHEEL:
            case WM_MOUSEHWHEEL: {
                if (!go) {
                    break;
                }
                int16_t delta = (int16_t)HIWORD(m->mouseData);
                uint32_t flags = (wp == WM_MOUSEHWHEEL) ? GI_WHEEL_HORIZONTAL : 0;
                push_ev(pack_ev(GI_EV_WHEEL, flags, (uint16_t)delta, 0, 0));
                return 1;
            }
            default:
                break;
        }
    }
    return CallNextHookEx(NULL, nCode, wp, lp);
}

static DWORD WINAPI hook_thread(LPVOID unused) {
    (void)unused;
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = (UINT)sizeof(wc);
    wc.lpfnWndProc = sink_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"GoInputRawSink";
    RegisterClassExW(&wc);

    g_sink = CreateWindowExW(0, L"GoInputRawSink", L"GoInputRawSink", WS_OVERLAPPED,
                             0, 0, 1, 1, NULL, NULL, inst, NULL);
    if (g_sink == NULL) {
        SetEvent(g_ready);
        return 1;
    }

    RAWINPUTDEVICE rid;
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x02; // mouse
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = g_sink;
    RegisterRawInputDevices(&rid, 1, (UINT)sizeof(rid));

    g_keyboard_hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_proc, inst, 0);
    g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_proc, inst, 0);
    if (g_keyboard_hook == NULL || g_mouse_hook == NULL) {
        if (g_keyboard_hook != NULL) {
            UnhookWindowsHookEx(g_keyboard_hook);
            g_keyboard_hook = NULL;
        }
        if (g_mouse_hook != NULL) {
            UnhookWindowsHookEx(g_mouse_hook);
            g_mouse_hook = NULL;
        }
        DestroyWindow(g_sink);
        g_sink = NULL;
        SetEvent(g_ready);
        return 2;
    }

    SetEvent(g_ready);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(g_keyboard_hook);
    UnhookWindowsHookEx(g_mouse_hook);
    g_keyboard_hook = NULL;
    g_mouse_hook = NULL;
    DestroyWindow(g_sink);
    g_sink = NULL;
    return 0;
}

static void push_cmd(uint8_t cmd) {
    LONG tail = g_cmd_tail;
    LONG next = (tail + 1) & (LONG)GI_CMD_MASK;
    if (next == g_cmd_head) {
        return; // full: drop rather than block the reader
    }
    g_cmd_ring[tail] = cmd;
    MemoryBarrier();
    InterlockedExchange(&g_cmd_tail, next);
}

static int cmd_eq(const char *s, size_t n, const char *lit) {
    size_t i = 0;
    while (lit[i] != '\0') {
        if (i >= n) {
            return 0;
        }
        char c = s[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != lit[i]) {
            return 0;
        }
        i++;
    }
    return i == n;
}

static uint8_t parse_cmd(const char *s, size_t n) {
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) {
        n--;
    }
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) {
        i++;
    }
    const char *w = s + i;
    size_t wn = n - i;
    if (wn == 0) {
        return GI_CMD_TOGGLE; // bare Enter is the fast pause/resume toggle
    }
    if (cmd_eq(w, wn, "pause") || cmd_eq(w, wn, "off") || cmd_eq(w, wn, "stop")) {
        return GI_CMD_PAUSE;
    }
    if (cmd_eq(w, wn, "resume") || cmd_eq(w, wn, "on") || cmd_eq(w, wn, "start")) {
        return GI_CMD_RESUME;
    }
    if (cmd_eq(w, wn, "toggle") || cmd_eq(w, wn, "t")) {
        return GI_CMD_TOGGLE;
    }
    if (cmd_eq(w, wn, "status") || cmd_eq(w, wn, "s")) {
        return GI_CMD_STATUS;
    }
    if (cmd_eq(w, wn, "quit") || cmd_eq(w, wn, "exit") || cmd_eq(w, wn, "q")) {
        return GI_CMD_QUIT;
    }
    return GI_CMD_HELP;
}

static DWORD WINAPI cmd_reader_thread(LPVOID unused) {
    (void)unused;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (in == NULL || in == INVALID_HANDLE_VALUE) {
        return 0;
    }
    char line[128];
    size_t len = 0;
    char buf[64];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(in, buf, (DWORD)sizeof(buf), &got, NULL) || got == 0) {
            if (len > 0) {
                push_cmd(parse_cmd(line, len));
            }
            break;
        }
        for (DWORD i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\r') {
                continue;
            }
            if (c == '\n') {
                push_cmd(parse_cmd(line, len));
                len = 0;
            } else if (len < sizeof(line)) {
                line[len++] = c;
            }
        }
    }
    return 0;
}

// Start the hook thread. Returns 1 once hooks and raw input are installed, 0 on failure.
int32_t gi_sender_start(void) {
    if (g_thread != NULL) {
        return 1;
    }
    ensure_dpi_aware();
    // 1 ms Sleep granularity for the Blood main loop (batches flush every 8 ms).
    (void)timeBeginPeriod(1);
    InterlockedExchange(&g_head, 0);
    InterlockedExchange(&g_tail, 0);
    InterlockedExchange(&g_mode, 0);
    InterlockedExchange(&g_cmd_head, 0);
    InterlockedExchange(&g_cmd_tail, 0);
    g_hotkey_down = 0;
    g_abs_valid = 0;
    g_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_ready == NULL) {
        return 0;
    }
    g_thread = CreateThread(NULL, 0, hook_thread, 0, 0, &g_tid);
    if (g_thread == NULL) {
        CloseHandle(g_ready);
        g_ready = NULL;
        return 0;
    }
    DWORD waited = WaitForSingleObject(g_ready, 3000);
    int ok = (waited == WAIT_OBJECT_0 && g_keyboard_hook != NULL && g_mouse_hook != NULL);
    if (!ok) {
        if (g_tid != 0) {
            PostThreadMessageW(g_tid, WM_QUIT, 0, 0);
        }
        WaitForSingleObject(g_thread, 1000);
        CloseHandle(g_thread);
        g_thread = NULL;
        CloseHandle(g_ready);
        g_ready = NULL;
        g_tid = 0;
        return 0;
    }
    g_cmd_thread = CreateThread(NULL, 0, cmd_reader_thread, NULL, 0, NULL);
    return 1;
}

void gi_sender_stop(void) {
    if (g_cmd_thread != NULL) {
        CancelSynchronousIo(g_cmd_thread);
        CloseHandle(g_cmd_thread);
        g_cmd_thread = NULL;
    }
    if (g_thread == NULL) {
        return;
    }
    PostThreadMessageW(g_tid, WM_QUIT, 0, 0);
    WaitForSingleObject(g_thread, 2000);
    CloseHandle(g_thread);
    g_thread = NULL;
    if (g_ready != NULL) {
        CloseHandle(g_ready);
        g_ready = NULL;
    }
    g_tid = 0;
    InterlockedExchange(&g_mode, 0);
    (void)timeEndPeriod(1);
}


// MSI pointer speed slider value (SPI_GETMOUSESPEED, 1..20); 0 when unavailable. Kept in Hello
// for wire compatibility; v3 pointer positions are integrated by the sender.
int32_t gi_sender_mouse_speed(void) {
    int speed = 0;
    if (!SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0)) {
        return 0;
    }
    if (speed < 1 || speed > 20) {
        return 0;
    }
    return (int32_t)speed;
}

// Read HKCU\Control Panel\Mouse\MouseSpeed (REG_SZ "0"/"1" or REG_DWORD). Some Windows builds
// report all-zero values from SPI_GETMOUSE even while the registry has Enhance Pointer
// Precision enabled, so this is the fallback for the acceleration flag.
static int reg_mouse_speed(void) {
    wchar_t buf[32];
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Mouse", L"MouseSpeed",
                     RRF_RT_REG_SZ | RRF_RT_REG_DWORD, &type, buf, &cb) != ERROR_SUCCESS) {
        return 1;
    }
    if (type == REG_DWORD) {
        return (int)*(const DWORD *)buf;
    }
    int v = 0;
    DWORD digits = cb / sizeof(wchar_t);
    for (DWORD i = 0; i < digits && buf[i] >= L'0' && buf[i] <= L'9'; i++) {
        v = v * 10 + (int)(buf[i] - L'0');
    }
    return v;
}

// Packed MSI pointer configuration for the sender-side Windows ballistics integrator:
//   bits 0..15  sensitivity 1..20 (default 10)
//   bit  16     Enhance Pointer Precision enabled
//   bits 32..63 system DPI (>= 96, default 96)
uint64_t gi_sender_mouse_config(void) {
    ensure_dpi_aware();
    int speed = 0;
    if (!SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0) || speed < 1 || speed > 20) {
        speed = 10;
    }
    int accel[3] = {0, 0, 0};
    uint64_t epp = 0;
    if (SystemParametersInfoW(SPI_GETMOUSE, 0, accel, 0) && (accel[0] || accel[1] || accel[2])) {
        epp = accel[2] != 0 ? 1u : 0u;
    } else {
        epp = reg_mouse_speed() != 0 ? 1u : 0u;
    }
    UINT dpi = GetDpiForSystem();
    if (dpi < 96u) {
        dpi = 96u;
    }
    return ((uint64_t)dpi << 32) | (epp << 16) | (uint64_t)(uint32_t)speed;
}

// Packed screen size: low 32 bits width, high 32 bits height (physical pixels).
uint64_t gi_sender_screen(void) {
    ensure_dpi_aware();
    return ((uint64_t)(uint32_t)g_screen_h << 32) | (uint64_t)(uint32_t)g_screen_w;
}

// Enter Go mode: start swallowing input and leave the MSI cursor where it is (the right edge
// where it left the MSI screen). It stays put because WM_MOUSEMOVE is swallowed and all cursor
// movement from here on is forwarded through raw input, so there is no visible jump.
uint32_t gi_sender_enter_go(void) {
    ensure_dpi_aware();
    InterlockedExchange(&g_mode, 1);
    return 0;
}

// Leave Go mode: warp the cursor to the right edge at the normalized y (Go is on the right),
// then pass input through.
uint32_t gi_sender_enter_local(uint32_t ny) {
    ensure_dpi_aware();
    if (ny > 65535u) {
        ny = 65535u;
    }
    InterlockedExchange(&g_mode, 0);
    int w = g_screen_w > 0 ? g_screen_w : 1;
    int h = g_screen_h > 0 ? g_screen_h : 1;
    int py = (int)(((uint64_t)ny * (uint64_t)(h - 1)) / 65535u);
    SetCursorPos(w - 1, py);
    g_abs_valid = 0;
    return 0;
}

// Pop one console command (GI_CMD_*), or GI_CMD_NONE when none is pending. Non-blocking.
int32_t gi_sender_poll_command(void) {
    LONG head = g_cmd_head;
    MemoryBarrier();
    if (head == g_cmd_tail) {
        return GI_CMD_NONE;
    }
    uint8_t cmd = g_cmd_ring[head];
    MemoryBarrier();
    InterlockedExchange(&g_cmd_head, (head + 1) & (LONG)GI_CMD_MASK);
    return (int32_t)cmd;
}

// Pop one folded event; 0 when the ring is empty. Special kinds: 0xF0 edge-enter, 0xF1 force-local.
uint64_t gi_sender_next_event(void) {
    LONG head = g_head;
    MemoryBarrier();
    if (head == g_tail) {
        return 0;
    }
    uint64_t v = g_ring[head];
    MemoryBarrier();
    g_head = (head + 1) & (LONG)GI_RING_MASK;
    return v;
}
