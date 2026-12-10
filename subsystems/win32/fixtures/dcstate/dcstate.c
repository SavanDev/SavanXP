/*
 * dcstate.exe -- A device context's state, as Windows XP keeps it: the
 * viewport and window origins, the clipping rectangles a program sets and
 * GetClipBox, SaveDC and RestoreDC, and the stock DEFAULT_GUI_FONT. It draws
 * on a 64x48 memory bitmap and writes what it reads back, rectangles of
 * colour found row by row; no handle or address. The same file runs on
 * Windows XP, in the harness and on SavanXP.
 *
 * IntersectClipRect and ExcludeClipRect are only checked not to fail: on
 * Windows XP they answer COMPLEXREGION whatever the region becomes, even
 * empty, where SSW answers what it is, as GetClipBox does on both
 * (docs/userland/WIN32.md, "user32 and gdi32").
 */
#include <windows.h>

static void say(const char *text) {
    DWORD written = 0;
    DWORD length = 0;
    while (text[length] != 0) {
        ++length;
    }
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, length, &written, NULL);
}

static void say_int(long v) {
    char t[16];
    int n = 0;
    unsigned long u = v < 0 ? (unsigned long)-v : (unsigned long)v;
    do {
        t[n++] = (char)('0' + u % 10u);
        u /= 10u;
    } while (u != 0);
    if (v < 0) {
        say("-");
    }
    char out[16];
    for (int i = 0; i < n; ++i) {
        out[i] = t[n - 1 - i];
    }
    out[n] = 0;
    say(out);
}

static void say_rect(const RECT *r) {
    say_int(r->left);
    say(",");
    say_int(r->top);
    say(",");
    say_int(r->right);
    say(",");
    say_int(r->bottom);
}

#define W 64
#define H 48
#define INK 0x000000ffu

static HDC g_dc;
static HBITMAP g_bitmap;
static HGDIOBJ g_old;

static void wipe(void) {
    RECT all = {0, 0, W, H};
    FillRect(g_dc, &all, (HBRUSH)GetStockObject(WHITE_BRUSH));
}

/* A new device context on the white bitmap: no origin, no clip. */
static void clear(void) {
    if (g_dc != NULL) {
        SelectObject(g_dc, g_old);
        DeleteDC(g_dc);
    }
    g_dc = CreateCompatibleDC(NULL);
    g_old = SelectObject(g_dc, g_bitmap);
    wipe();
}

/* Where the ink is on the bitmap, in device pixels, read with no origin and
 * no clip: the box around it. */
static void say_ink(const char *what) {
    POINT vp, wo;
    GetViewportOrgEx(g_dc, &vp);
    GetWindowOrgEx(g_dc, &wo);
    SetViewportOrgEx(g_dc, 0, 0, NULL);
    SetWindowOrgEx(g_dc, 0, 0, NULL);
    RECT box = {W, H, -1, -1};
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            if ((GetPixel(g_dc, x, y) & 0xffffffu) == INK) {
                if (x < box.left) box.left = x;
                if (y < box.top) box.top = y;
                if (x + 1 > box.right) box.right = x + 1;
                if (y + 1 > box.bottom) box.bottom = y + 1;
            }
        }
    }
    SetViewportOrgEx(g_dc, vp.x, vp.y, NULL);
    SetWindowOrgEx(g_dc, wo.x, wo.y, NULL);
    say("  ");
    say(what);
    say(": ink ");
    if (box.right < 0) {
        say("none");
    } else {
        say_rect(&box);
    }
    say("\r\n");
}

static void ink(int left, int top, int right, int bottom) {
    RECT r = {left, top, right, bottom};
    HBRUSH b = CreateSolidBrush(INK);
    FillRect(g_dc, &r, b);
    DeleteObject(b);
}

/* A clipping call's answer: anything but ERROR (0). */
static void say_done(const char *what, int result) {
    say("  ");
    say(what);
    say(result != 0 ? " done\r\n" : " failed\r\n");
}

static void say_clip(const char *what) {
    RECT box;
    const int kind = GetClipBox(g_dc, &box);
    say("  ");
    say(what);
    say(": GetClipBox ");
    say_int(kind);
    say(" ");
    say_rect(&box);
    say("\r\n");
}

static void origins(void) {
    say("origins\r\n");
    clear();
    POINT old;
    SetViewportOrgEx(g_dc, 10, 5, &old);
    say("  SetViewportOrgEx old ");
    say_int(old.x);
    say(",");
    say_int(old.y);
    say("\r\n");
    ink(0, 0, 4, 4);
    say_ink("viewport 10,5, fill 0,0,4,4");
    clear();
    SetWindowOrgEx(g_dc, 3, 2, &old);
    ink(3, 2, 7, 6);
    say_ink("window 3,2, fill 3,2,7,6");
    clear();
    SetViewportOrgEx(g_dc, 10, 5, NULL);
    SetWindowOrgEx(g_dc, 3, 2, NULL);
    OffsetViewportOrgEx(g_dc, 1, 1, &old);
    say("  OffsetViewportOrgEx old ");
    say_int(old.x);
    say(",");
    say_int(old.y);
    say("\r\n");
    ink(3, 2, 5, 4);
    say_ink("viewport 11,6 and window 3,2, fill 3,2,5,4");
    say_clip("with both origins");
    POINT vp, wo;
    GetViewportOrgEx(g_dc, &vp);
    GetWindowOrgEx(g_dc, &wo);
    say("  origins ");
    say_int(vp.x);
    say(",");
    say_int(vp.y);
    say(" ");
    say_int(wo.x);
    say(",");
    say_int(wo.y);
    say("\r\n");
}

static void clipping(void) {
    say("clipping\r\n");
    clear();
    say_clip("none set");
    say_done("IntersectClipRect", IntersectClipRect(g_dc, 8, 8, 40, 30));
    say_clip("intersected");
    ink(0, 0, W, H);
    say_ink("filled all");
    clear();
    IntersectClipRect(g_dc, 8, 8, 40, 30);
    say_done("ExcludeClipRect", ExcludeClipRect(g_dc, 8, 8, 20, 30));
    say_clip("excluded the left");
    ink(0, 0, W, H);
    say_ink("filled all");
    say_done("ExcludeClipRect", ExcludeClipRect(g_dc, 20, 12, 30, 20));
    say_clip("a hole in the middle");
    clear();
    SetViewportOrgEx(g_dc, 10, 10, NULL);
    IntersectClipRect(g_dc, 0, 0, 10, 10);
    say_clip("intersected under viewport 10,10");
    SetViewportOrgEx(g_dc, 0, 0, NULL);
    say_clip("viewport back to 0,0");
    ink(0, 0, W, H);
    say_ink("filled all");
    clear();
    say_done("IntersectClipRect empty", IntersectClipRect(g_dc, 5, 5, 5, 5));
    say_clip("empty");
}

static void saving(void) {
    say("saving\r\n");
    clear();
    say("  SaveDC ");
    say_int(SaveDC(g_dc));
    say("\r\n");
    SetViewportOrgEx(g_dc, 20, 20, NULL);
    IntersectClipRect(g_dc, 0, 0, 5, 5);
    SetTextColor(g_dc, 0x00123456u);
    say("  SaveDC ");
    say_int(SaveDC(g_dc));
    say("\r\n");
    SetViewportOrgEx(g_dc, 30, 30, NULL);
    IntersectClipRect(g_dc, 0, 0, 1, 1);
    say("  RestoreDC -1 ");
    say_int(RestoreDC(g_dc, -1));
    say("\r\n");
    ink(0, 0, W, H);
    say_ink("restored to the second, filled all");
    say_clip("restored to the second");
    say("  text colour ");
    say_int((long)GetTextColor(g_dc));
    say("\r\n");
    say("  RestoreDC 1 ");
    say_int(RestoreDC(g_dc, 1));
    say("\r\n");
    wipe();
    ink(0, 0, 2, 2);
    say_ink("restored to the first, filled 0,0,2,2");
    say("  text colour ");
    say_int((long)GetTextColor(g_dc));
    say("\r\n");
    say("  RestoreDC -1 with nothing saved ");
    say_int(RestoreDC(g_dc, -1));
    say("\r\n");
    say("  SaveDC again ");
    say_int(SaveDC(g_dc));
    say("\r\n");
    say("  RestoreDC 5 ");
    say_int(RestoreDC(g_dc, 5));
    say("\r\n");
    say("  RestoreDC 1 ");
    say_int(RestoreDC(g_dc, 1));
    say("\r\n");
}

static void gui_font(void) {
    say("DEFAULT_GUI_FONT\r\n");
    HGDIOBJ f = GetStockObject(DEFAULT_GUI_FONT);
    say("  same each time ");
    say(f != NULL && f == GetStockObject(DEFAULT_GUI_FONT) ? "yes" : "no");
    say(", not SYSTEM_FONT ");
    say(f != GetStockObject(SYSTEM_FONT) ? "yes" : "no");
    say("\r\n");
    LOGFONTW lf;
    const int got = GetObjectW(f, sizeof lf, &lf);
    char face[LF_FACESIZE + 1];
    int n = 0;
    while (n < LF_FACESIZE && lf.lfFaceName[n] != 0) {
        face[n] = lf.lfFaceName[n] < 0x80u ? (char)lf.lfFaceName[n] : '?';
        ++n;
    }
    face[n] = 0;
    say("  GetObjectW ");
    say_int(got);
    say(" height ");
    say_int(lf.lfHeight);
    say(" weight ");
    say_int(lf.lfWeight);
    say(" charset ");
    say_int(lf.lfCharSet);
    say(" face [");
    say(face);
    say("]\r\n");
    HGDIOBJ old = SelectObject(g_dc, f);
    TEXTMETRICW tm;
    GetTextMetricsW(g_dc, &tm);
    say("  metrics height ");
    say_int(tm.tmHeight);
    say(" ascent ");
    say_int(tm.tmAscent);
    say(" average ");
    say_int(tm.tmAveCharWidth);
    say("\r\n");
    SelectObject(g_dc, old);
}

void start(void) {
    say("dcstate\r\n");
    HDC screen = GetDC(NULL);
    g_bitmap = CreateCompatibleBitmap(screen, W, H);
    ReleaseDC(NULL, screen);
    origins();
    clipping();
    saving();
    gui_font();
    SelectObject(g_dc, g_old);
    DeleteDC(g_dc);
    DeleteObject(g_bitmap);
    ExitProcess(0);
}
