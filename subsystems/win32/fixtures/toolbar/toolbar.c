/*
 * toolbar.exe and toolbar6.exe -- where comctl32's toolbar puts a button and
 * its image, plain, checked and pressed (WIN32_WORDPAD_ROADMAP.md, WP10).
 * The two are this one program: toolbar6.exe carries a manifest that asks
 * for the common controls' version 6, as WordPad's does, and toolbar.exe
 * none, so Windows XP gives each its own comctl32.
 *
 * For a classic and a flat toolbar, and for a classic one made flat and then
 * not (MFC's CToolBar sizes its bars so), it writes each button's rectangle,
 * and for the classic one where the first pixel of its image is, from the
 * button's top left: when a flat bar paints on Windows XP varies from run to
 * run.
 * The images are a black block on white; the search leaves out the two
 * pixels of each edge, which a flat button may draw black.
 */
#include <windows.h>
#include <commctrl.h>

#include "../kernel/print.h"

DECLSPEC_IMPORT HMODULE WINAPI GetModuleHandleW(LPCWSTR name);
DECLSPEC_IMPORT void WINAPI InitCommonControls(void);
DECLSPEC_IMPORT void WINAPI Sleep(DWORD milliseconds);


static const char *const k_states[4] = {"plain", "checked", "pressed", "checked and pressed"};

/* The first black pixel inside r's edges, row by row; -1, -1 for none. */
static void first_black(HDC dc, RECT r, int *dx, int *dy) {
    for (int y = r.top + 2; y < r.bottom - 2; ++y) {
        for (int x = r.left + 2; x < r.right - 2; ++x) {
            if (GetPixel(dc, x, y) == 0) {
                *dx = x - r.left;
                *dy = y - r.top;
                return;
            }
        }
    }
    *dx = -1;
    *dy = -1;
}

static void pump(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        DispatchMessageW(&msg);
    }
}

static void bar(HWND parent, const char *label, DWORD made, DWORD then, int images) {
    const DWORD base = WS_CHILD | WS_VISIBLE | CCS_NODIVIDER | CCS_NORESIZE | CCS_NOPARENTALIGN;
    HWND tb = CreateWindowExW(0, TOOLBARCLASSNAMEW, NULL, base | made, 0, 0, 390, 32, parent, (HMENU)1, NULL, NULL);
    SendMessageW(tb, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    SendMessageW(tb, TB_SETBITMAPSIZE, 0, MAKELONG(16, 15));
    SendMessageW(tb, TB_SETBUTTONSIZE, 0, MAKELONG(23, 22));
    HDC screen = GetDC(NULL);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP strip = CreateCompatibleBitmap(screen, 16, 15);
    HGDIOBJ old = SelectObject(memory, strip);
    RECT all = {0, 0, 16, 15};
    FillRect(memory, &all, (HBRUSH)GetStockObject(WHITE_BRUSH));
    RECT block = {3, 2, 13, 13};
    FillRect(memory, &block, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SelectObject(memory, old);
    DeleteDC(memory);
    ReleaseDC(NULL, screen);
    TBADDBITMAP add = {NULL, (UINT_PTR)strip};
    SendMessageW(tb, TB_ADDBITMAP, 1, (LPARAM)&add);
    TBBUTTON buttons[4];
    for (int i = 0; i < 4; ++i) {
        buttons[i].iBitmap = 0;
        buttons[i].idCommand = 101 + i;
        buttons[i].fsState = TBSTATE_ENABLED;
        buttons[i].fsStyle = TBSTYLE_CHECK;
        buttons[i].bReserved[0] = buttons[i].bReserved[1] = 0;
        buttons[i].dwData = 0;
        buttons[i].iString = -1;
    }
    buttons[1].fsState |= TBSTATE_CHECKED;
    buttons[2].fsState |= TBSTATE_PRESSED;
    buttons[3].fsState |= TBSTATE_CHECKED | TBSTATE_PRESSED;
    SendMessageW(tb, TB_ADDBUTTONSW, 4, (LPARAM)buttons);
    if (then != made) {
        SetWindowLongW(tb, GWL_STYLE, base | then);
    }
    InvalidateRect(tb, NULL, TRUE);
    UpdateWindow(tb);
    pump();
    /* A flat bar finishes its painting a moment later on Windows XP. */
    Sleep(300);
    pump();
    say(label);
    say("\r\n");
    HDC dc = GetDC(tb);
    for (int i = 0; i < 4; ++i) {
        RECT r;
        SendMessageW(tb, TB_GETITEMRECT, (WPARAM)i, (LPARAM)&r);
        int dx;
        int dy;
        first_black(dc, r, &dx, &dy);
        say("  ");
        say(k_states[i]);
        say(": rect ");
        say_int(r.left);
        say(",");
        say_int(r.top);
        say(",");
        say_int(r.right);
        say(",");
        say_int(r.bottom);
        if (images) {
            say(" image at ");
            say_int(dx);
            say(",");
            say_int(dy);
        }
        say("\r\n");
    }
    ReleaseDC(tb, dc);
    DestroyWindow(tb);
    DeleteObject(strip);
}

/* What comctl32's DllGetVersion answers, which MFC reads to choose how to
 * lay its bars out. */
static void version(void) {
    typedef struct {
        DWORD cbSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformID;
    } dll_version;
    typedef LONG(WINAPI * get_version)(dll_version *);
    get_version get = (get_version)GetProcAddress(GetModuleHandleW((LPCWSTR)L"comctl32.dll"), "DllGetVersion");
    say("version");
    if (get == 0) {
        say(" none\r\n");
        return;
    }
    dll_version v;
    v.cbSize = sizeof v;
    const LONG hr = get(&v);
    say(" result ");
    say_int((int)hr);
    say(" ");
    say_int((int)v.dwMajorVersion);
    say(".");
    say_int((int)v.dwMinorVersion);
    say(" build ");
    say_int((int)v.dwBuildNumber);
    say(" platform ");
    say_int((int)v.dwPlatformID);
    say("\r\n");
}

void start(void) {
    InitCommonControls();
    /* The parent paints first and leaves its child alone. */
    HWND top = CreateWindowExW(0, (LPCWSTR)L"STATIC", (LPCWSTR)L"", WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, 400, 100,
                               NULL, NULL, GetModuleHandleW(NULL), NULL);
    UpdateWindow(top);
    pump();
    say("toolbar\r\n");
    version();
    bar(top, "classic", 0, 0, 1);
    bar(top, "flat", TBSTYLE_FLAT, TBSTYLE_FLAT, 0);
    bar(top, "made flat, then classic", TBSTYLE_FLAT, 0, 0);
    DestroyWindow(top);
    ExitProcess(0);
}
