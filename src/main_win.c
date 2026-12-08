/*
 * main_win.c - Windows frontend (pure Win32: GDI video, waveOut audio, XInput).
 * No third-party libraries needed.
 *
 * Build (MinGW-w64):  gcc -O2 -std=gnu99 -mwindows main_win.c gbc.c -o GBCEmu.exe -lgdi32 -lcomdlg32 -lwinmm -lshell32
 * Build (MSVC):       cl /O2 main_win.c gbc.c user32.lib gdi32.lib comdlg32.lib winmm.lib shell32.lib
 */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gbc.h"

#pragma comment(lib, "Winmm.lib")

#define APP_NAME "GBC Emulator"
#define SAMPLE_RATE 48000
#define NUM_ABUF 8
#define ABUF_FRAMES 2048
#define FRAME_HZ_NUM 4194304.0
#define FRAME_DOTS 70224.0

enum {
    IDM_OPEN = 100, IDM_RESET, IDM_EXIT, IDM_PAUSE, IDM_MUTE, IDM_FULLSCREEN, IDM_COLOR,
    IDM_SAVE_STATE, IDM_LOAD_STATE, IDM_ABOUT, IDM_SCALE1 = 120, IDM_SCALE2, IDM_SCALE3, IDM_SCALE4,
    IDM_SCALE5, IDM_SCALE6, IDM_SLOT0 = 140
};

static GBC *g_gb;
static HWND g_hwnd;
static HMENU g_menu;
static int g_scale = 4, g_paused, g_muted, g_fullscreen, g_color = 1, g_loaded, g_slot;
static char g_rom_path[MAX_PATH];
static uint32_t g_pixels[GBC_SCREEN_W * GBC_SCREEN_H];
static BITMAPINFO g_bmi;
static WINDOWPLACEMENT g_wp = {sizeof(WINDOWPLACEMENT)};
static LONG g_saved_style;

/* ------------------------------------------------------------ audio */
static HWAVEOUT g_wo;
static WAVEHDR g_hdr[NUM_ABUF];
static int16_t g_abuf[NUM_ABUF][ABUF_FRAMES * 2];
static int g_audio_ok;

static void audio_init(void)
{
    WAVEFORMATEX wf;
    memset(&wf, 0, sizeof wf);
    wf.wFormatTag = WAVE_FORMAT_PCM; wf.nChannels = 2; wf.nSamplesPerSec = SAMPLE_RATE;
    wf.wBitsPerSample = 16; wf.nBlockAlign = 4; wf.nAvgBytesPerSec = SAMPLE_RATE * 4;
    if (waveOutOpen(&g_wo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) return;
    for (int i = 0; i < NUM_ABUF; i++) {
        memset(&g_hdr[i], 0, sizeof g_hdr[i]);
        g_hdr[i].lpData = (LPSTR)g_abuf[i];
        g_hdr[i].dwBufferLength = 0;
        g_hdr[i].dwFlags = 0;
    }
    g_audio_ok = 1;
}

static int audio_queued(void)
{
    int n = 0;
    for (int i = 0; i < NUM_ABUF; i++)
        if ((g_hdr[i].dwFlags & WHDR_PREPARED) && !(g_hdr[i].dwFlags & WHDR_DONE)) n++;
    return n;
}

static void audio_submit(const int16_t *data, size_t frames)
{
    if (!g_audio_ok || !frames) return;
    if (frames > ABUF_FRAMES) frames = ABUF_FRAMES;
    for (int i = 0; i < NUM_ABUF; i++) {
        WAVEHDR *h = &g_hdr[i];
        if ((h->dwFlags & WHDR_PREPARED) && !(h->dwFlags & WHDR_DONE)) continue; /* still playing */
        if (h->dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_wo, h, sizeof *h);
        memcpy(g_abuf[i], data, frames * 4);
        h->lpData = (LPSTR)g_abuf[i];
        h->dwBufferLength = (DWORD)(frames * 4);
        h->dwFlags = 0;
        waveOutPrepareHeader(g_wo, h, sizeof *h);
        waveOutWrite(g_wo, h, sizeof *h);
        return;
    }
    /* all buffers busy: drop this chunk (keeps latency bounded) */
}

static void audio_close(void)
{
    if (!g_audio_ok) return;
    waveOutReset(g_wo);
    for (int i = 0; i < NUM_ABUF; i++)
        if (g_hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_wo, &g_hdr[i], sizeof g_hdr[i]);
    waveOutClose(g_wo);
    g_audio_ok = 0;
}

/* ------------------------------------------------------------ input */
typedef struct { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } XPad;
typedef struct { DWORD packet; XPad pad; } XState;
typedef DWORD (WINAPI *XGetStateFn)(DWORD, XState *);
static XGetStateFn g_xget;

static void xinput_init(void)
{
    HMODULE m = LoadLibraryA("xinput1_4.dll");
    if (!m) m = LoadLibraryA("xinput1_3.dll");
    if (!m) m = LoadLibraryA("xinput9_1_0.dll");
    if (m) g_xget = (XGetStateFn)GetProcAddress(m, "XInputGetState");
}

static uint8_t read_input(void)
{
    uint8_t k = 0;
    if (GetForegroundWindow() == g_hwnd) {
        #define KEY(vk) (GetAsyncKeyState(vk) & 0x8000)
        if (KEY(VK_RIGHT)) k |= GBC_KEY_RIGHT;
        if (KEY(VK_LEFT)) k |= GBC_KEY_LEFT;
        if (KEY(VK_UP)) k |= GBC_KEY_UP;
        if (KEY(VK_DOWN)) k |= GBC_KEY_DOWN;
        if (KEY('X') || KEY('S')) k |= GBC_KEY_A;
        if (KEY('Z') || KEY('A')) k |= GBC_KEY_B;
        if (KEY(VK_BACK) || KEY(VK_RSHIFT)) k |= GBC_KEY_SELECT;
        if (KEY(VK_RETURN)) k |= GBC_KEY_START;
        #undef KEY
    }
    if (g_xget) {
        XState st;
        memset(&st, 0, sizeof st);
        if (g_xget(0, &st) == ERROR_SUCCESS) {
            WORD b = st.pad.buttons;
            if (b & 0x0001 || st.pad.ly > 16000) k |= GBC_KEY_UP;
            if (b & 0x0002 || st.pad.ly < -16000) k |= GBC_KEY_DOWN;
            if (b & 0x0004 || st.pad.lx < -16000) k |= GBC_KEY_LEFT;
            if (b & 0x0008 || st.pad.lx > 16000) k |= GBC_KEY_RIGHT;
            if (b & 0x0010) k |= GBC_KEY_START;
            if (b & 0x0020) k |= GBC_KEY_SELECT;
            if (b & (0x1000 | 0x8000)) k |= GBC_KEY_A;
            if (b & (0x2000 | 0x4000)) k |= GBC_KEY_B;
        }
    }
    return k;
}

/* ------------------------------------------------------------ files */
static void make_path(char *out, const char *rom, const char *ext)
{
    strncpy(out, rom, MAX_PATH - 8); out[MAX_PATH - 8] = 0;
    char *dot = strrchr(out, '.'), *sl = strrchr(out, '\\');
    if (dot && (!sl || dot > sl)) *dot = 0;
    strcat(out, ext);
}

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    uint8_t *d = (uint8_t *)malloc((size_t)n);
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    *size = (size_t)n;
    return d;
}

static int write_file(const char *path, const void *d, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t w = fwrite(d, 1, n, f);
    fclose(f);
    return w == n;
}


static void load_battery(void)
{
    FILE *f;
    uint8_t *data;
    size_t n;
    size_t read_size;

    if (!g_loaded || !gbc_has_battery(g_gb))
        return;

    n = gbc_save_size(g_gb);
    if (!n)
        return;

    char p[MAX_PATH];
    make_path(p, g_rom_path, ".sav");
    f = fopen(p, "rb");

    if (!f)
        return; // No previous save exists yet.

    data = (uint8_t *)malloc(n);

    if (!data) {
        fclose(f);
        return;
    }

    read_size = fread(data, 1, n, f);
    fclose(f);

    if (read_size == n) {
        gbc_save_set(g_gb, data, n);
        printf("Battery save loaded: %s\n", p);
    } else {
        printf("Battery save has incorrect size.\n");
    }

    free(data);
}

static void save_battery(void)
{
    if (!g_loaded || !gbc_has_battery(g_gb) || !gbc_save_size(g_gb)) return;
    size_t n = gbc_save_size(g_gb);
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) return;
    gbc_save_get(g_gb, buf);
    char p[MAX_PATH]; make_path(p, g_rom_path, ".sav");
    if (write_file(p, buf, n)) gbc_save_clear_dirty(g_gb);
    free(buf);
}

static void state_path(char *p)
{
    char ext[16]; sprintf(ext, ".ss%d", g_slot);
    make_path(p, g_rom_path, ext);
}

static void set_title(double fps)
{
    char t[256];
    if (g_loaded) {
        if (fps >= 0) sprintf(t, "%s - %s%s [%.1f fps]", APP_NAME, gbc_title(g_gb), g_paused ? " (paused)" : "", fps);
        else sprintf(t, "%s - %s", APP_NAME, gbc_title(g_gb));
    } else strcpy(t, APP_NAME " - drop a ROM or use File > Open");
    SetWindowTextA(g_hwnd, t);
}

static void do_save_state(void)
{
    if (!g_loaded) return;
    size_t n = gbc_state_size(g_gb);
    uint8_t *b = (uint8_t *)malloc(n);
    if (!b) return;
    gbc_state_save(g_gb, b);
    char p[MAX_PATH]; state_path(p);
    if (!write_file(p, b, n)) MessageBoxA(g_hwnd, "Could not write save state.", APP_NAME, MB_ICONERROR);
    free(b);
}

static void do_load_state(void)
{
    if (!g_loaded) return;
    char p[MAX_PATH]; state_path(p);
    size_t n;
    uint8_t *b = read_file(p, &n);
    if (!b) return;
    if (gbc_state_load(g_gb, b, n)) MessageBoxA(g_hwnd, "Save state does not match this ROM.", APP_NAME, MB_ICONERROR);
    free(b);
}

static int load_rom(const char *path)
{
    size_t n;
    uint8_t *d = read_file(path, &n);
    if (!d) { MessageBoxA(g_hwnd, "Could not read the file.", APP_NAME, MB_ICONERROR); return 0; }
    save_battery();
    int r = gbc_load_rom(g_gb, d, n);
    free(d);
    if (r) {
        MessageBoxA(g_hwnd, r == 2 ? "This cartridge type (mapper) is not supported yet.\n"
                                     "Supported: ROM-only, MBC1, MBC2, MBC3 (with RTC), MBC5."
                                   : "Not a valid Game Boy ROM.", APP_NAME, MB_ICONERROR);
        return 0;
    }
    strncpy(g_rom_path, path, MAX_PATH - 1); g_rom_path[MAX_PATH - 1] = 0;
    g_loaded = 1;
    gbc_set_color_correction(g_gb, g_color);
    if (gbc_has_battery(g_gb)) {
        char p[MAX_PATH]; make_path(p, path, ".sav");
        size_t sn; uint8_t *sd = read_file(p, &sn);
        if (sd) { gbc_save_set(g_gb, sd, sn); free(sd); }
    }
    set_title(-1);
    return 1;
}

static void open_dialog(void)
{
    char file[MAX_PATH] = "";
    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn; ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = "Game Boy ROMs (*.gb;*.gbc)\0*.gb;*.gbc\0All files\0*.*\0";
    ofn.lpstrFile = file; ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (GetOpenFileNameA(&ofn)) load_rom(file);
}

/* ------------------------------------------------------------ window */
static void paint(HDC dc)
{
    RECT rc; GetClientRect(g_hwnd, &rc);
    int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return;
    int s = cw / GBC_SCREEN_W < ch / GBC_SCREEN_H ? cw / GBC_SCREEN_W : ch / GBC_SCREEN_H;
    int w, h;
    if (s >= 1) { w = GBC_SCREEN_W * s; h = GBC_SCREEN_H * s; }
    else {
        w = cw; h = cw * GBC_SCREEN_H / GBC_SCREEN_W;
        if (h > ch) { h = ch; w = ch * GBC_SCREEN_W / GBC_SCREEN_H; }
    }
    int x = (cw - w) / 2, y = (ch - h) / 2;
    HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RECT r;
    if (y > 0) { r.left = 0; r.top = 0; r.right = cw; r.bottom = y; FillRect(dc, &r, black);
                 r.top = y + h; r.bottom = ch; FillRect(dc, &r, black); }
    if (x > 0) { r.left = 0; r.top = y; r.right = x; r.bottom = y + h; FillRect(dc, &r, black);
                 r.left = x + w; r.right = cw; FillRect(dc, &r, black); }
    SetStretchBltMode(dc, COLORONCOLOR);
    StretchDIBits(dc, x, y, w, h, 0, 0, GBC_SCREEN_W, GBC_SCREEN_H, g_pixels, &g_bmi, DIB_RGB_COLORS, SRCCOPY);
}

static void redraw(void)
{
    HDC dc = GetDC(g_hwnd);
    if (dc) { paint(dc); ReleaseDC(g_hwnd, dc); }
}

static void apply_scale(int s)
{
    g_scale = s;
    if (g_fullscreen) return;
    if (IsZoomed(g_hwnd)) ShowWindow(g_hwnd, SW_RESTORE);
    RECT r = {0, 0, GBC_SCREEN_W * s, GBC_SCREEN_H * s};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
    SetWindowPos(g_hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
    for (int i = 1; i <= 6; i++) CheckMenuItem(g_menu, IDM_SCALE1 + i - 1, i == s ? MF_CHECKED : MF_UNCHECKED);
}

static void toggle_fullscreen(void)
{
    if (!g_fullscreen) {
        g_saved_style = GetWindowLong(g_hwnd, GWL_STYLE);
        GetWindowPlacement(g_hwnd, &g_wp);
        MONITORINFO mi; mi.cbSize = sizeof mi;
        HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
        GetMonitorInfo(mon, &mi);
        SetMenu(g_hwnd, NULL);
        SetWindowLong(g_hwnd, GWL_STYLE, g_saved_style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        ShowCursor(FALSE);
        g_fullscreen = 1;
    } else {
        g_fullscreen = 0;
        SetWindowLong(g_hwnd, GWL_STYLE, g_saved_style);
        SetMenu(g_hwnd, g_menu);
        SetWindowPlacement(g_hwnd, &g_wp);
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        ShowCursor(TRUE);
    }
    CheckMenuItem(g_menu, IDM_FULLSCREEN, g_fullscreen ? MF_CHECKED : MF_UNCHECKED);
}

static void toggle_pause(void)
{
    g_paused = !g_paused;
    CheckMenuItem(g_menu, IDM_PAUSE, g_paused ? MF_CHECKED : MF_UNCHECKED);
    set_title(-1);
}

static void command(int id)
{
    switch (id) {
    case IDM_OPEN: open_dialog(); break;
    case IDM_RESET: if (g_loaded) { save_battery(); gbc_reset(g_gb); } break;
    case IDM_EXIT: DestroyWindow(g_hwnd); break;
    case IDM_PAUSE: toggle_pause(); break;
    case IDM_MUTE: g_muted = !g_muted; CheckMenuItem(g_menu, IDM_MUTE, g_muted ? MF_CHECKED : MF_UNCHECKED); break;
    case IDM_FULLSCREEN: toggle_fullscreen(); break;
    case IDM_COLOR:
        g_color = !g_color; gbc_set_color_correction(g_gb, g_color);
        CheckMenuItem(g_menu, IDM_COLOR, g_color ? MF_CHECKED : MF_UNCHECKED); break;
    case IDM_SAVE_STATE: do_save_state(); break;
    case IDM_LOAD_STATE: do_load_state(); break;
    case IDM_ABOUT:
        MessageBoxA(g_hwnd,
            "GBC Emulator\n\nA Game Boy Color emulator written in C.\n"
            "Core design informed by SameBoy (MIT, (c) Lior Halphon).\n\n"
            "Controls\n  Arrows: D-pad    X / S: A    Z / A: B\n  Enter: Start    Backspace / R-Shift: Select\n"
            "  P: pause    Tab (hold): fast forward    M: mute\n  F5: save state    F8: load state    F1-F4 (with Ctrl): slot\n"
            "  F11: fullscreen    Esc: leave fullscreen\n\nXInput controllers are supported.",
            "About", MB_ICONINFORMATION);
        break;
    default:
        if (id >= IDM_SCALE1 && id <= IDM_SCALE6) apply_scale(id - IDM_SCALE1 + 1);
        else if (id >= IDM_SLOT0 && id < IDM_SLOT0 + 4) {
            g_slot = id - IDM_SLOT0;
            for (int i = 0; i < 4; i++) CheckMenuItem(g_menu, IDM_SLOT0 + i, i == g_slot ? MF_CHECKED : MF_UNCHECKED);
        }
    }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_COMMAND: command(LOWORD(w)); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        paint(dc);
        EndPaint(h, &ps);
        return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_DROPFILES: {
        char p[MAX_PATH];
        if (DragQueryFileA((HDROP)w, 0, p, MAX_PATH)) load_rom(p);
        DragFinish((HDROP)w);
        return 0; }
    case WM_KEYDOWN:
        if (l & (1 << 30)) break; /* ignore auto-repeat */
        switch (w) {
        case 'P': toggle_pause(); break;
        case 'M': command(IDM_MUTE); break;
        case VK_F5: do_save_state(); break;
        case VK_F8: do_load_state(); break;
        case VK_F11: toggle_fullscreen(); break;
        case VK_ESCAPE: if (g_fullscreen) toggle_fullscreen(); break;
        case VK_F1: case VK_F2: case VK_F3: case VK_F4:
            if (GetKeyState(VK_CONTROL) & 0x8000) command(IDM_SLOT0 + (int)(w - VK_F1));
            break;
        }
        break;
    case WM_SYSKEYDOWN:
        if (w == VK_RETURN && (l & (1 << 29))) { toggle_fullscreen(); return 0; }
        break;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

static HMENU build_menu(void)
{
    HMENU bar = CreateMenu(), file = CreatePopupMenu(), emu = CreatePopupMenu(), view = CreatePopupMenu(), scale = CreatePopupMenu(), slot = CreatePopupMenu(), help = CreatePopupMenu();
    AppendMenuA(file, MF_STRING, IDM_OPEN, "&Open ROM...");
    AppendMenuA(file, MF_STRING, IDM_RESET, "&Reset");
    AppendMenuA(file, MF_SEPARATOR, 0, NULL);
    AppendMenuA(file, MF_STRING, IDM_EXIT, "E&xit");
    AppendMenuA(emu, MF_STRING, IDM_PAUSE, "&Pause\tP");
    AppendMenuA(emu, MF_STRING, IDM_MUTE, "&Mute\tM");
    AppendMenuA(emu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(emu, MF_STRING, IDM_SAVE_STATE, "&Save state\tF5");
    AppendMenuA(emu, MF_STRING, IDM_LOAD_STATE, "&Load state\tF8");
    for (int i = 0; i < 4; i++) {
        char t[32]; sprintf(t, "Slot &%d\tCtrl+F%d", i + 1, i + 1);
        AppendMenuA(slot, MF_STRING | (i == 0 ? MF_CHECKED : 0), IDM_SLOT0 + i, t);
    }
    AppendMenuA(emu, MF_POPUP, (UINT_PTR)slot, "State s&lot");
    for (int i = 1; i <= 6; i++) {
        char t[16]; sprintf(t, "%dx", i);
        AppendMenuA(scale, MF_STRING | (i == 4 ? MF_CHECKED : 0), IDM_SCALE1 + i - 1, t);
    }
    AppendMenuA(view, MF_POPUP, (UINT_PTR)scale, "&Window size");
    AppendMenuA(view, MF_STRING, IDM_FULLSCREEN, "&Fullscreen\tF11");
    AppendMenuA(view, MF_STRING | MF_CHECKED, IDM_COLOR, "&Color correction");
    AppendMenuA(help, MF_STRING, IDM_ABOUT, "&About / Controls");
    AppendMenuA(bar, MF_POPUP, (UINT_PTR)file, "&File");
    AppendMenuA(bar, MF_POPUP, (UINT_PTR)emu, "&Emulation");
    AppendMenuA(bar, MF_POPUP, (UINT_PTR)view, "&View");
    AppendMenuA(bar, MF_POPUP, (UINT_PTR)help, "&Help");
    return bar;
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    g_gb = gbc_new();
    if (!g_gb) return 1;
    gbc_set_sample_rate(g_gb, SAMPLE_RATE);

    memset(&g_bmi, 0, sizeof g_bmi);
    g_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    g_bmi.bmiHeader.biWidth = GBC_SCREEN_W;
    g_bmi.bmiHeader.biHeight = -GBC_SCREEN_H;
    g_bmi.bmiHeader.biPlanes = 1; g_bmi.bmiHeader.biBitCount = 32; g_bmi.bmiHeader.biCompression = BI_RGB;

    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc; wc.hInstance = hi; wc.lpszClassName = "GBCEmuWnd";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassA(&wc);

    g_menu = build_menu();
    RECT r = {0, 0, GBC_SCREEN_W * g_scale, GBC_SCREEN_H * g_scale};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
    g_hwnd = CreateWindowA("GBCEmuWnd", APP_NAME, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, NULL, g_menu, hi, NULL);
    DragAcceptFiles(g_hwnd, TRUE);
    CheckMenuItem(g_menu, IDM_SCALE1 + g_scale - 1, MF_CHECKED);
    ShowWindow(g_hwnd, show);
    set_title(-1);

    timeBeginPeriod(1);
    audio_init();
    xinput_init();

    if (__argc > 1) load_rom(__argv[1]);

    load_battery();

    LARGE_INTEGER freq, now, next;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&next);
    const double frame_ticks = (double)freq.QuadPart * FRAME_DOTS / FRAME_HZ_NUM;
    double fps_acc = 0; int fps_frames = 0; LARGE_INTEGER fps_t = next;
    DWORD last_save = GetTickCount();
    static int16_t abuf[ABUF_FRAMES * 2];
    MSG msg;

    for (;;) {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto done;
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!g_loaded || g_paused) { Sleep(15); QueryPerformanceCounter(&next); continue; }

        int fast = (GetForegroundWindow() == g_hwnd) && (GetAsyncKeyState(VK_TAB) & 0x8000);
        QueryPerformanceCounter(&now);
        if (!fast) {
            if (now.QuadPart < next.QuadPart) {
                double ms = (double)(next.QuadPart - now.QuadPart) * 1000.0 / (double)freq.QuadPart;
                if (ms > 2.0) Sleep(1);
                continue;
            }
            next.QuadPart += (LONGLONG)frame_ticks;
            if (now.QuadPart - next.QuadPart > (LONGLONG)(frame_ticks * 5)) next = now;
        } else next = now;

        int reps = fast ? 6 : 1;
        for (int i = 0; i < reps; i++) {
            gbc_set_buttons(g_gb, read_input());
            gbc_run_frame(g_gb);
            size_t n = gbc_read_audio(g_gb, abuf, ABUF_FRAMES);
            if (!fast && !g_muted) audio_submit(abuf, n);
            else if (fast) while (gbc_read_audio(g_gb, abuf, ABUF_FRAMES)) {}
        }
        memcpy(g_pixels, gbc_framebuffer(g_gb), sizeof g_pixels);
        redraw();

        fps_frames += reps;
        QueryPerformanceCounter(&now);
        fps_acc = (double)(now.QuadPart - fps_t.QuadPart) / (double)freq.QuadPart;
        if (fps_acc >= 1.0) {
            set_title(fps_frames / fps_acc);
            fps_frames = 0; fps_t = now;
        }
        if (gbc_save_dirty(g_gb) && GetTickCount() - last_save > 3000) { save_battery(); last_save = GetTickCount(); }
    }
done:
    save_battery();
    audio_close();
    timeEndPeriod(1);
    gbc_free(g_gb);
    return 0;
}
