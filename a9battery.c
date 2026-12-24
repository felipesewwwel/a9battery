// a9battery: tiny tray icon showing the battery of an ATK A9 (or any ATK / VXE NearLink mouse)
// on the "NK mouse NANO dongle" 373B:1216, or on its USB cable (A9: 373B:1263, VXE R1 NK: 373B:124C).
// On the A9 cable the request target must be 00 (the mouse itself), on the dongle 01.
//
// Protocol ported from krisgfx9/Wireless-Device-Battery-Monitor, src/drivers/atk_bitmouse.cpp:
//   Output report 08 on vendor collection FF05:0001, 64 bytes:
//     [08][checksum][72][02][00][01][cmd][01][00 ...], checksum = sum(bytes 2..63) & 0xFF
//     cmd 07 = battery level, cmd 0F = charging flag
//   Reply: [08][72][status][seq][00][cmd][01][value]...; status FF = error.
//   No reply = the mouse is asleep or off; we keep showing the last value.
//
// Lightweight by design: no CRT-heavy code, no threads, one timer, the working set is trimmed
// after every poll, and the HID device is opened only for the ~10 ms a query takes.

#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define _WIN32_WINNT 0x0A00  // Windows 10+ (per-monitor DPI APIs)
#define WINVER 0x0A00
#include <windows.h>
#include <shellapi.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <wchar.h>

#define VID            0x373B
#define PID_DONGLE     0x1216
#define PID_CABLE      0x124C   // VXE R1 NK cable
#define PID_A9_CABLE   0x1263   // ATK A9 Plus 2.0 NK on its USB cable
#define WM_TRAY        (WM_APP + 1)
#define ID_TIMER       1
#define POLL_OK_MS     (30 * 1000)       // re-read every 30 seconds (a read takes ~10 ms)
#define POLL_RETRY_MS  (15 * 1000)       // mouse asleep / not found: try again in 15 seconds
#define PLUG_DELAY_MS  (20 * 1000)       // after a USB plug / unplug, leave the device to ATK HUB first
#define LOW_LEVEL      15
#define IDM_REFRESH    100
#define IDM_STARTUP    101
#define IDM_EXIT       102

static const wchar_t kAppName[] = L"A9 Battery";
static const wchar_t kRunKey[]  = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static NOTIFYICONDATAW g_nid;
static HICON g_icon;
static int  g_level = -1;      // last known level, -1 = never read
static BOOL g_charging;
static BOOL g_stale;           // last poll failed (asleep), showing the old value
static BOOL g_lowWarned;
static SYSTEMTIME g_lastRead;
static UINT g_taskbarCreated;

// ---------------------------------------------------------------- HID

// Sends `cmd` and returns its one-byte payload, or -1.
// target 00 = the device itself (mouse on its USB cable), 01 = the mouse behind the dongle.
static int Query(HANDLE h, USHORT outLen, USHORT inLen, BYTE target, BYTE cmd) {
    BYTE out[128] = {0}, in[128];
    if (outLen < 64 || outLen > sizeof out || inLen < 8 || inLen > sizeof in) return -1;
    out[0] = 0x08; out[2] = 0x72; out[3] = 0x02; out[5] = target; out[6] = cmd; out[7] = 0x01;
    unsigned sum = 0;
    for (int i = 2; i < outLen; i++) sum += out[i];
    out[1] = (BYTE)sum;

    HidD_FlushQueue(h);
    OVERLAPPED ov = {0};
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return -1;
    int result = -1;
    DWORD n;
    if (WriteFile(h, out, outLen, NULL, &ov) || GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, 500) != WAIT_OBJECT_0) CancelIo(h);
        if (GetOverlappedResult(h, &ov, &n, TRUE)) {
            ULONGLONG end = GetTickCount64() + 700;
            for (;;) {
                LONGLONG left = (LONGLONG)(end - GetTickCount64());
                if (left <= 0) break;
                ResetEvent(ov.hEvent);
                n = 0;
                BOOL ok = FALSE;
                if (ReadFile(h, in, inLen, NULL, &ov) || GetLastError() == ERROR_IO_PENDING) {
                    if (WaitForSingleObject(ov.hEvent, (DWORD)left) != WAIT_OBJECT_0) CancelIo(h);
                    ok = GetOverlappedResult(h, &ov, &n, TRUE);
                }
                if (!ok) break;
                if (n < 8 || in[0] != 0x08 || in[1] != 0x72 || in[5] != cmd) continue;  // other traffic
                if (in[2] != 0xFF) result = in[7];
                break;
            }
        }
    }
    CloseHandle(ov.hEvent);
    return result;
}

// Finds the FF05:0001 collection of the cable or dongle and reads level + charging.
// Returns TRUE on a valid reading.
static BOOL ReadBattery(int* level, BOOL* charging) {
    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return FALSE;

    BOOL found = FALSE;
    // USB cables first (fresh reading while charging), then the 2.4 GHz dongle.
    static const USHORT pids[] = { PID_A9_CABLE, PID_CABLE, PID_DONGLE };
    for (int pass = 0; pass < 3 && !found; pass++) {
        USHORT wantPid = pids[pass];
        BOOL wired = wantPid != PID_DONGLE;
        SP_DEVICE_INTERFACE_DATA ifd = { sizeof ifd };
        for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &ifd); i++) {
            union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; BYTE raw[1024]; } det;
            det.d.cbSize = sizeof det.d;
            if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, &det.d, sizeof det, NULL, NULL)) continue;

            // Cheap path check before opening anything.
            wchar_t want[32];
            swprintf(want, 32, L"vid_%04x&pid_%04x", VID, wantPid);
            wchar_t lower[512];
            int k = 0;
            for (; det.d.DevicePath[k] && k < 511; k++) lower[k] = towlower(det.d.DevicePath[k]);
            lower[k] = 0;
            if (!wcsstr(lower, want)) continue;

            HANDLE h = CreateFileW(det.d.DevicePath, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                                   FILE_FLAG_OVERLAPPED, NULL);
            if (h == INVALID_HANDLE_VALUE) continue;
            PHIDP_PREPARSED_DATA pp;
            HIDP_CAPS caps;
            BOOL match = FALSE;
            if (HidD_GetPreparsedData(h, &pp)) {
                match = HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS && caps.UsagePage == 0xFF05 &&
                        caps.Usage == 0x0001 && caps.OutputReportByteLength >= 64 &&
                        caps.InputReportByteLength >= 8;
                HidD_FreePreparsedData(pp);
            }
            if (match) {
                USHORT ol = caps.OutputReportByteLength, il = caps.InputReportByteLength;
                // The A9 cable only answers target 00; the dongle (and VXE R1 NK cable) answer 01.
                BYTE target = wantPid == PID_DONGLE ? 0x01 : 0x00;
                int lv = Query(h, ol, il, target, 0x07);
                if ((lv < 1 || lv > 100) && wired) {
                    target ^= 0x01;
                    lv = Query(h, ol, il, target, 0x07);
                }
                if (lv >= 1 && lv <= 100) {
                    *level = lv;
                    // cmd 0F = GetBatteryChargingStatus (1 = charging). It drops to 0 when the charge
                    // completes even with the cable still in. (cmd 08 is the work mode, not charging.)
                    *charging = Query(h, ol, il, target, 0x0F) == 1;
                    found = TRUE;
                }
            }
            CloseHandle(h);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

// ---------------------------------------------------------------- icon

// Draws the percentage as the tray icon: white normally, amber when low, red when critical,
// green while charging; dimmed when the reading is stale (mouse asleep).
static HICON MakeIcon(void) {
    int sz = MulDiv(16, GetDpiForSystem(), 96);  // tray icons are 16 px at 100 % scaling

    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = sz;
    bi.bmiHeader.biHeight = -sz;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    DWORD* px;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&px, NULL, 0);
    HGDIOBJ oldBmp = SelectObject(dc, color);
    ZeroMemory(px, sz * sz * 4);

    wchar_t txt[8];
    if (g_level < 0) wcscpy(txt, L"--");
    else swprintf(txt, 8, L"%d", g_level);
    int len = (int)wcslen(txt);

    // Hand-drawn 1 px stroke pixel font (fonts break apart when drawn this thin at 16 px).
    // Each glyph row is a bitmask, leftmost pixel = highest bit of the glyph width.
    static const struct { char c; BYTE w, h; BYTE rows[9]; } kGlyphs[] = {
        {'0', 4, 9, {6, 9, 9, 9, 9, 9, 9, 9, 6}},
        {'1', 2, 9, {1, 3, 1, 1, 1, 1, 1, 1, 1}},
        {'2', 4, 9, {6, 9, 1, 1, 2, 4, 8, 8, 15}},
        {'3', 4, 9, {6, 9, 1, 1, 6, 1, 1, 9, 6}},
        {'4', 4, 9, {1, 3, 5, 9, 9, 15, 1, 1, 1}},
        {'5', 4, 9, {15, 8, 8, 14, 1, 1, 1, 9, 6}},
        {'6', 4, 9, {6, 9, 8, 8, 14, 9, 9, 9, 6}},
        {'7', 4, 9, {15, 1, 1, 2, 2, 4, 4, 4, 4}},
        {'8', 4, 9, {6, 9, 9, 9, 6, 9, 9, 9, 6}},
        {'9', 4, 9, {6, 9, 9, 9, 7, 1, 1, 9, 6}},
        {'-', 3, 9, {0, 0, 0, 0, 7, 0, 0, 0, 0}},
        {'%', 3, 5, {5, 1, 2, 4, 5}},  // small, sits on the baseline
    };
    if (g_level >= 0) wcscat(txt, L"%");
    len = (int)wcslen(txt);
    int idx[8], total = 0, n = 0;
    for (int i = 0; i < len; i++)
        for (int k = 0; k < (int)(sizeof kGlyphs / sizeof kGlyphs[0]); k++)
            if (kGlyphs[k].c == (char)txt[i]) { idx[n++] = k; total += kGlyphs[k].w + (n > 1); break; }
    int s = sz / 16 > 0 ? sz / 16 : 1;  // integer scale on high-DPI screens
    int x = (sz - total * s) / 2, base = (sz + 9 * s) / 2;  // baseline: 9 px digits centered
    if (x < 0) x = 0;
    for (int i = 0; i < n; i++) {
        const BYTE w = kGlyphs[idx[i]].w, h = kGlyphs[idx[i]].h;
        for (int row = 0; row < h; row++)
            for (int col = 0; col < w; col++)
                if (kGlyphs[idx[i]].rows[row] & (1 << (w - 1 - col)))
                    for (int dy = 0; dy < s; dy++)
                        for (int dx = 0; dx < s; dx++) {
                            int px_x = x + col * s + dx, px_y = base - (h - row) * s + dy;
                            if (px_x >= 0 && px_x < sz && px_y >= 0 && px_y < sz) px[px_y * sz + px_x] = 0xFFFFFF;
                        }
        x += (w + 1) * s;
    }

    BYTE r = 255, g = 255, b = 255;
    if (g_charging)                     { r = 80;  g = 220; b = 100; }
    else if (g_level >= 0 && g_level <= 10)        { r = 255; g = 70;  b = 70; }
    else if (g_level >= 0 && g_level <= LOW_LEVEL) { r = 255; g = 180; b = 40; }
    BYTE alphaMax = g_stale || g_level < 0 ? 150 : 255;

    for (int i = 0; i < sz * sz; i++) {
        BYTE a = (BYTE)(px[i] & 0xFF);  // GDI wrote white on black; any channel is coverage
        a = (BYTE)(a * alphaMax / 255);
        px[i] = ((DWORD)a << 24) | ((DWORD)(r * a / 255) << 16) | ((DWORD)(g * a / 255) << 8) | (b * a / 255);
    }


    SelectObject(dc, oldBmp);
    DeleteDC(dc);

    HBITMAP mask = CreateBitmap(sz, sz, 1, 1, NULL);
    ICONINFO ii = { TRUE, 0, 0, mask, color };
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

static void UpdateTray(DWORD msg) {
    HICON icon = MakeIcon();
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    g_nid.hIcon = icon;
    if (g_level < 0)
        swprintf(g_nid.szTip, 128, L"ATK A9: no reading yet (move the mouse to wake it)");
    else if (g_stale)
        swprintf(g_nid.szTip, 128, L"ATK A9: %d%%%s\nMouse asleep, last read %02d:%02d", g_level,
                 g_charging ? L" (charging)" : L"", g_lastRead.wHour, g_lastRead.wMinute);
    else
        swprintf(g_nid.szTip, 128, L"ATK A9: %d%%%s", g_level, g_charging ? L" (charging)" : L"");
    Shell_NotifyIconW(msg, &g_nid);
    if (msg == NIM_ADD) {
        g_nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
    }
    if (g_icon) DestroyIcon(g_icon);
    g_icon = icon;
}

// TRUE while the ATK HUB window is in front: it is talking to the mouse, so stay off the line.
static BOOL AtkHubActive(void) {
    wchar_t title[64];
    HWND fg = GetForegroundWindow();
    return fg && GetWindowTextW(fg, title, 64) && wcsncmp(title, L"ATK HUB", 7) == 0;
}

static void Poll(HWND hwnd) {
    int level;
    BOOL charging;
    if (AtkHubActive()) {
        SetTimer(hwnd, ID_TIMER, POLL_RETRY_MS, NULL);
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
        return;
    }
    if (ReadBattery(&level, &charging)) {
        g_level = level;
        g_charging = charging;
        g_stale = FALSE;
        GetLocalTime(&g_lastRead);
        if (!charging && level <= LOW_LEVEL && !g_lowWarned) {
            g_lowWarned = TRUE;
            NOTIFYICONDATAW n = g_nid;
            n.uFlags = NIF_INFO;
            n.dwInfoFlags = NIIF_WARNING;
            wcscpy(n.szInfoTitle, L"ATK A9 battery low");
            swprintf(n.szInfo, 256, L"%d%% left. Time to charge the mouse.", level);
            Shell_NotifyIconW(NIM_MODIFY, &n);
        }
        if (charging || level > LOW_LEVEL + 5) g_lowWarned = FALSE;
        SetTimer(hwnd, ID_TIMER, POLL_OK_MS, NULL);
    } else {
        g_stale = TRUE;
        SetTimer(hwnd, ID_TIMER, POLL_RETRY_MS, NULL);
    }
    UpdateTray(NIM_MODIFY);
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);  // give pages back
}

// ---------------------------------------------------------------- startup toggle

static BOOL StartupEnabled(void) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k)) return FALSE;
    BOOL on = RegQueryValueExW(k, kAppName, NULL, NULL, NULL, NULL) == ERROR_SUCCESS;
    RegCloseKey(k);
    return on;
}

static void SetStartup(BOOL on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k)) return;
    if (on) {
        wchar_t path[MAX_PATH + 2] = L"\"";
        GetModuleFileNameW(NULL, path + 1, MAX_PATH);
        wcscat(path, L"\"");
        RegSetValueExW(k, kAppName, 0, REG_SZ, (BYTE*)path, (DWORD)((wcslen(path) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, kAppName);
    }
    RegCloseKey(k);
}

// ---------------------------------------------------------------- window

static void ShowMenu(HWND hwnd) {
    HMENU m = CreatePopupMenu();
    wchar_t head[64];
    if (g_level < 0) wcscpy(head, L"ATK A9: no reading");
    else swprintf(head, 64, L"ATK A9: %d%%%s", g_level, g_charging ? L" (charging)" : L"");
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, head);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_REFRESH, L"Refresh now");
    AppendMenuW(m, MF_STRING | (StartupEnabled() ? MF_CHECKED : 0), IDM_STARTUP, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        Poll(hwnd);
        return 0;
    case WM_TRAY:
        switch (LOWORD(lp)) {
        case WM_CONTEXTMENU:
        case WM_RBUTTONUP: ShowMenu(hwnd); break;
        case NIN_SELECT:
        case WM_LBUTTONDBLCLK: Poll(hwnd); break;
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_REFRESH: Poll(hwnd); break;
        case IDM_STARTUP: SetStartup(!StartupEnabled()); break;
        case IDM_EXIT: DestroyWindow(hwnd); break;
        }
        return 0;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC) SetTimer(hwnd, ID_TIMER, 5000, NULL);  // re-read after sleep
        return TRUE;
    case WM_DEVICECHANGE:  // cable plugged / unplugged: re-read once things settle
        // Wait long enough for ATK HUB to finish its own handshake with a newly plugged mouse;
        // querying in the middle of it made ATK HUB fail to recognize the mouse.
        if (wp == 0x0007 /* DBT_DEVNODES_CHANGED */) SetTimer(hwnd, ID_TIMER, PLUG_DELAY_MS, NULL);
        return TRUE;
    case WM_DPICHANGED:
        UpdateTray(NIM_MODIFY);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == g_taskbarCreated && msg) {  // Explorer restarted: put the icon back
        UpdateTray(NIM_ADD);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show) {
    (void)prev; (void)cmd; (void)show;
    HANDLE single = CreateMutexW(NULL, TRUE, L"Local\\A9BatteryTray");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSW wc = {0};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"A9BatteryWnd";
    RegisterClassW(&wc);
    // A hidden top-level window (not message-only) so it receives TaskbarCreated and power broadcasts.
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, kAppName, WS_POPUP, 0, 0, 0, 0,
                                NULL, NULL, inst, NULL);
    if (!hwnd) return 1;

    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uCallbackMessage = WM_TRAY;
    UpdateTray(NIM_ADD);
    Poll(hwnd);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_icon) DestroyIcon(g_icon);
    CloseHandle(single);
    return 0;
}
