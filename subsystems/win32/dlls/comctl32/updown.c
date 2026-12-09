/*
 * updown.c -- msctls_updown32, the up-down control (WIN32_WORDPAD_ROADMAP.md,
 * WP8e): two arrow buttons beside a buddy window, a position in a range,
 * UDN_DELTAPOS and WM_VSCROLL or WM_HSCROLL to the parent. comdlg32's Print
 * dialog puts one beside its number of copies; Windows XP's geometry for it
 * is fixtures/printdlg's. See docs/userland/WIN32.md, "Up-down control".
 */
#include "comctl32_private.h"

#define REPEAT_TIMER 1
#define REPEAT_FIRST 400
#define REPEAT_NEXT 100
/* How far the control overlaps a buddy with an edge, as Windows XP. */
#define BUDDY_OVERLAP 2

static const WCHAR k_old_proc[] = L"SxwUpDownOldProc";
static const WCHAR k_owner[] = L"SxwUpDownOwner";

typedef struct up_down {
    HWND hwnd;
    HWND buddy;
    int lower; /* the position the down arrow goes towards */
    int upper;
    int pos;
    int base;
    int pressed; /* 0 none, 1 the up (or right) button, -1 the down (or left) one */
    UDACCEL accel[8];
    int accel_count;
} up_down;

static up_down *ud_of(HWND h) {
    return (up_down *)GetWindowLongW(h, 0);
}

static int horizontal(const up_down *u) {
    return (GetWindowLongW(u->hwnd, GWL_STYLE) & UDS_HORZ) != 0;
}

static int clamp(const up_down *u, int pos) {
    const int lo = u->lower < u->upper ? u->lower : u->upper;
    const int hi = u->lower < u->upper ? u->upper : u->lower;
    return pos < lo ? lo : pos > hi ? hi : pos;
}

/* ---- The buddy's text ---------------------------------------------------------------------- */

static void write_buddy(up_down *u) {
    if (u->buddy == NULL || !(GetWindowLongW(u->hwnd, GWL_STYLE) & UDS_SETBUDDYINT)) {
        return;
    }
    WCHAR text[24];
    int n = 0;
    if (u->base == 16) {
        static const WCHAR digits[] = L"0123456789ABCDEF";
        unsigned v = (unsigned)u->pos;
        WCHAR rev[12];
        int r = 0;
        do {
            rev[r++] = digits[v & 15u];
            v >>= 4;
        } while (v != 0 || r < 4);
        text[n++] = '0';
        text[n++] = 'x';
        while (r > 0) {
            text[n++] = rev[--r];
        }
    } else {
        const int separators = !(GetWindowLongW(u->hwnd, GWL_STYLE) & UDS_NOTHOUSANDS);
        unsigned v = u->pos < 0 ? 0u - (unsigned)u->pos : (unsigned)u->pos;
        WCHAR rev[16];
        int r = 0;
        do {
            if (separators && r % 4 == 3) {
                rev[r++] = ',';
            }
            rev[r++] = (WCHAR)('0' + v % 10u);
            v /= 10u;
        } while (v != 0);
        if (u->pos < 0) {
            text[n++] = '-';
        }
        while (r > 0) {
            text[n++] = rev[--r];
        }
    }
    text[n] = 0;
    SetWindowTextW(u->buddy, text);
}

/* The buddy's number; FALSE when its text is not one. */
static BOOL read_buddy(up_down *u, int *pos) {
    WCHAR text[32];
    text[0] = 0;
    GetWindowTextW(u->buddy, text, 32);
    int i = 0;
    int negative = 0;
    int value = 0;
    int digits = 0;
    if (u->base == 16) {
        if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
            i = 2;
        }
        for (; text[i] != 0; ++i) {
            const WCHAR c = text[i];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                         : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                                                : -1;
            if (d < 0) {
                return FALSE;
            }
            value = value * 16 + d;
            ++digits;
        }
    } else {
        if (text[0] == '-') {
            negative = 1;
            i = 1;
        }
        for (; text[i] != 0; ++i) {
            if (text[i] == ',') {
                continue;
            }
            if (text[i] < '0' || text[i] > '9') {
                return FALSE;
            }
            value = value * 10 + (text[i] - '0');
            ++digits;
        }
    }
    if (digits == 0) {
        return FALSE;
    }
    *pos = negative ? -value : value;
    return TRUE;
}

static void sync_from_buddy(up_down *u) {
    int pos;
    if (u->buddy != NULL && (GetWindowLongW(u->hwnd, GWL_STYLE) & UDS_SETBUDDYINT) && read_buddy(u, &pos)) {
        u->pos = clamp(u, pos);
    }
}

/* ---- Moving -------------------------------------------------------------------------------- */

/* One step of the up (direction 1) or down (-1) button: UDN_DELTAPOS, which
 * may refuse it, the new position, then the parent's scroll message. The
 * pointer's steps end with SB_ENDSCROLL when the button is let go; the
 * keys' have none, as on Windows XP. */
static void step(up_down *u, int direction) {
    sync_from_buddy(u);
    int delta = u->accel_count > 0 ? (int)u->accel[0].nInc : 1;
    if (u->lower > u->upper) {
        delta = -delta;
    }
    delta *= direction;
    NMUPDOWN n;
    cc_zero(&n, sizeof n);
    n.hdr.hwndFrom = u->hwnd;
    n.hdr.idFrom = (UINT_PTR)GetDlgCtrlID(u->hwnd);
    n.hdr.code = UDN_DELTAPOS;
    n.iPos = u->pos;
    n.iDelta = delta;
    HWND parent = GetParent(u->hwnd);
    if (parent != NULL && SendMessageW(parent, WM_NOTIFY, n.hdr.idFrom, (LPARAM)&n) != 0) {
        return;
    }
    const int lo = u->lower < u->upper ? u->lower : u->upper;
    const int hi = u->lower < u->upper ? u->upper : u->lower;
    int pos = u->pos + n.iDelta;
    if (pos < lo || pos > hi) {
        if (GetWindowLongW(u->hwnd, GWL_STYLE) & UDS_WRAP) {
            pos = pos < lo ? hi : lo;
        } else {
            pos = pos < lo ? lo : hi;
        }
    }
    /* Told even when the position stays at the end of the range. */
    u->pos = pos;
    write_buddy(u);
    if (parent != NULL) {
        const UINT msg = horizontal(u) ? WM_HSCROLL : WM_VSCROLL;
        SendMessageW(parent, msg, MAKELONG(SB_THUMBPOSITION, (WORD)u->pos), (LPARAM)u->hwnd);
    }
}

static void end_scroll(up_down *u) {
    HWND parent = GetParent(u->hwnd);
    if (parent != NULL) {
        const UINT msg = horizontal(u) ? WM_HSCROLL : WM_VSCROLL;
        SendMessageW(parent, msg, MAKELONG(SB_ENDSCROLL, (WORD)u->pos), (LPARAM)u->hwnd);
    }
}

/* ---- The buddy ----------------------------------------------------------------------------- */

static LRESULT CALLBACK buddy_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    WNDPROC old = (WNDPROC)GetPropW(h, k_old_proc);
    HWND owner = (HWND)GetPropW(h, k_owner);
    if (msg == WM_KEYDOWN && (w == VK_UP || w == VK_DOWN) && owner != NULL && IsWindowEnabled(owner)) {
        up_down *u = ud_of(owner);
        if (u != NULL && (GetWindowLongW(owner, GWL_STYLE) & UDS_ARROWKEYS)) {
            step(u, w == VK_UP ? 1 : -1);
            return 0;
        }
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongW(h, GWL_WNDPROC, (LONG)old);
        RemovePropW(h, k_old_proc);
        RemovePropW(h, k_owner);
    }
    return old != NULL ? CallWindowProcW(old, h, msg, w, l) : DefWindowProcW(h, msg, w, l);
}

static void release_buddy(up_down *u) {
    if (u->buddy != NULL && IsWindow(u->buddy) && GetPropW(u->buddy, k_owner) == (HANDLE)u->hwnd) {
        SetWindowLongW(u->buddy, GWL_WNDPROC, (LONG)GetPropW(u->buddy, k_old_proc));
        RemovePropW(u->buddy, k_old_proc);
        RemovePropW(u->buddy, k_owner);
    }
}

/* The control placed against its buddy's right or left edge, as tall as
 * it and a scroll bar's width plus one wide (17 in the classic look,
 * whatever width it was made with), and the buddy narrowed by that width
 * less the overlap. */
static void align(up_down *u) {
    const DWORD style = (DWORD)GetWindowLongW(u->hwnd, GWL_STYLE);
    if (u->buddy == NULL || !(style & (UDS_ALIGNRIGHT | UDS_ALIGNLEFT))) {
        return;
    }
    HWND parent = GetParent(u->hwnd);
    RECT b;
    GetWindowRect(u->buddy, &b);
    MapWindowPoints(NULL, parent, (POINT *)&b, 2);
    const int width = GetSystemMetrics(SM_CXVSCROLL) + 1;
    const DWORD bstyle = (DWORD)GetWindowLongW(u->buddy, GWL_STYLE);
    const DWORD bex = (DWORD)GetWindowLongW(u->buddy, GWL_EXSTYLE);
    const int overlap = (bex & (WS_EX_CLIENTEDGE | WS_EX_STATICEDGE)) || (bstyle & WS_BORDER) ? BUDDY_OVERLAP : 0;
    int x;
    if (style & UDS_ALIGNRIGHT) {
        x = b.right - width;
        SetWindowPos(u->buddy, NULL, b.left, b.top, x + overlap - b.left, b.bottom - b.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
        x = b.left;
        SetWindowPos(u->buddy, NULL, b.left + width - overlap, b.top, b.right - (b.left + width - overlap),
                     b.bottom - b.top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    SetWindowPos(u->hwnd, NULL, x, b.top, width, b.bottom - b.top, SWP_NOZORDER | SWP_NOACTIVATE);
}

static HWND set_buddy(up_down *u, HWND buddy) {
    HWND old = u->buddy;
    release_buddy(u);
    u->buddy = buddy;
    if (buddy != NULL) {
        if ((GetWindowLongW(u->hwnd, GWL_STYLE) & UDS_ARROWKEYS) && GetPropW(buddy, k_old_proc) == NULL) {
            SetPropW(buddy, k_old_proc, (HANDLE)GetWindowLongW(buddy, GWL_WNDPROC));
            SetPropW(buddy, k_owner, (HANDLE)u->hwnd);
            SetWindowLongW(buddy, GWL_WNDPROC, (LONG)buddy_proc);
        }
        align(u);
        write_buddy(u);
    }
    return old;
}

/* ---- Drawing and the pointer --------------------------------------------------------------- */

static void button_rect(const up_down *u, int which, RECT *r) {
    GetClientRect(u->hwnd, r);
    if (horizontal(u)) {
        const int half = r->right / 2;
        if (which > 0) {
            r->left = half;
        } else {
            r->right = half;
        }
    } else {
        const int half = r->bottom / 2;
        if (which > 0) {
            r->bottom = half;
        } else {
            r->top = half;
        }
    }
}

static void draw_arrow(HDC dc, const RECT *r, int which, int horz, int enabled, int pushed) {
    const int cx = (r->left + r->right) / 2 + pushed;
    const int cy = (r->top + r->bottom) / 2 + pushed;
    const COLORREF ink = enabled ? GetSysColor(COLOR_BTNTEXT) : GetSysColor(COLOR_GRAYTEXT);
    for (int i = 0; i < 3; ++i) {
        for (int j = -i; j <= i; ++j) {
            int x;
            int y;
            if (horz) {
                x = which > 0 ? cx - 1 + i : cx + 1 - i;
                y = cy + j;
            } else {
                x = cx + j;
                y = which > 0 ? cy - 1 + i : cy + 1 - i;
            }
            if (!enabled) {
                SetPixel(dc, x + 1, y + 1, GetSysColor(COLOR_BTNHIGHLIGHT));
            }
            SetPixel(dc, x, y, ink);
        }
    }
}

static void paint(up_down *u, HDC dc) {
    const int enabled = IsWindowEnabled(u->hwnd);
    for (int which = 1; which >= -1; which -= 2) {
        RECT r;
        button_rect(u, which, &r);
        FillRect(dc, &r, GetSysColorBrush(COLOR_BTNFACE));
        const int pushed = enabled && u->pressed == which;
        DrawEdge(dc, &r, pushed ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT);
        draw_arrow(dc, &r, which, horizontal(u), enabled, pushed);
    }
}

static int button_at(const up_down *u, int x, int y) {
    RECT r;
    button_rect(u, 1, &r);
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom ? 1 : -1;
}

/* ---- The window procedure ------------------------------------------------------------------ */

static LRESULT CALLBACK ud_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    up_down *u = ud_of(h);
    switch (msg) {
    case WM_CREATE: {
        u = cc_alloc(sizeof *u);
        if (u == NULL) {
            return -1;
        }
        u->hwnd = h;
        u->lower = 100; /* Windows' starting range: 100 down to 0 */
        u->upper = 0;
        u->base = 10;
        SetWindowLongW(h, 0, (LONG)u);
        if (GetWindowLongW(h, GWL_STYLE) & UDS_AUTOBUDDY) {
            set_buddy(u, GetWindow(h, GW_HWNDPREV));
        }
        return 0;
    }
    case WM_NCDESTROY:
        if (u != NULL) {
            release_buddy(u);
            cc_free(u);
            SetWindowLongW(h, 0, 0);
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (u != NULL) {
            paint(u, dc);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ENABLE:
        InvalidateRect(h, NULL, TRUE);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (u != NULL && IsWindowEnabled(h)) {
            u->pressed = button_at(u, (short)LOWORD(l), (short)HIWORD(l));
            SetCapture(h);
            if (u->buddy != NULL) {
                SetFocus(u->buddy);
            }
            InvalidateRect(h, NULL, FALSE);
            step(u, u->pressed);
            SetTimer(h, REPEAT_TIMER, REPEAT_FIRST, NULL);
        }
        return 0;
    case WM_TIMER:
        if (u != NULL && w == REPEAT_TIMER && u->pressed != 0) {
            SetTimer(h, REPEAT_TIMER, REPEAT_NEXT, NULL);
            step(u, u->pressed);
        }
        return 0;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        if (u != NULL && u->pressed != 0) {
            u->pressed = 0;
            KillTimer(h, REPEAT_TIMER);
            if (msg == WM_LBUTTONUP) {
                ReleaseCapture();
            }
            InvalidateRect(h, NULL, FALSE);
            end_scroll(u);
        }
        return 0;
    case UDM_SETRANGE:
        if (u != NULL) {
            u->upper = (short)LOWORD(l);
            u->lower = (short)HIWORD(l);
        }
        return 0;
    case UDM_GETRANGE:
        return u != NULL ? MAKELONG((WORD)u->upper, (WORD)u->lower) : 0;
    case UDM_SETRANGE32:
        if (u != NULL) {
            u->lower = (int)w;
            u->upper = (int)l;
        }
        return 0;
    case UDM_GETRANGE32:
        if (u != NULL) {
            if (w != 0) {
                *(int *)w = u->lower;
            }
            if (l != 0) {
                *(int *)l = u->upper;
            }
        }
        return 0;
    case UDM_SETPOS:
    case UDM_SETPOS32: {
        if (u == NULL) {
            return 0;
        }
        sync_from_buddy(u);
        const int old = u->pos;
        u->pos = clamp(u, msg == UDM_SETPOS ? (short)LOWORD(l) : (int)l);
        write_buddy(u);
        return msg == UDM_SETPOS ? (LRESULT)(WORD)old : (LRESULT)old;
    }
    case UDM_GETPOS:
    case UDM_GETPOS32: {
        if (u == NULL) {
            return 0;
        }
        int error = 0;
        if (u->buddy != NULL && (GetWindowLongW(h, GWL_STYLE) & UDS_SETBUDDYINT)) {
            int pos;
            if (read_buddy(u, &pos)) {
                u->pos = clamp(u, pos);
            } else {
                error = 1;
            }
        }
        if (msg == UDM_GETPOS32) {
            if (l != 0) {
                *(BOOL *)l = error;
            }
            return u->pos;
        }
        return MAKELONG((WORD)u->pos, error ? 1 : 0);
    }
    case UDM_SETBUDDY:
        return u != NULL ? (LRESULT)set_buddy(u, (HWND)w) : 0;
    case UDM_GETBUDDY:
        return u != NULL ? (LRESULT)u->buddy : 0;
    case UDM_SETBASE: {
        if (u == NULL || (w != 10 && w != 16)) {
            return 0;
        }
        const int old = u->base;
        u->base = (int)w;
        write_buddy(u);
        return old;
    }
    case UDM_GETBASE:
        return u != NULL ? u->base : 0;
    case UDM_SETACCEL:
        if (u != NULL) {
            const UDACCEL *a = (const UDACCEL *)l;
            u->accel_count = 0;
            for (UINT i = 0; a != NULL && i < (UINT)w && i < 8; ++i) {
                u->accel[u->accel_count++] = a[i];
            }
        }
        return TRUE;
    case UDM_GETACCEL: {
        if (u == NULL) {
            return 0;
        }
        UDACCEL *a = (UDACCEL *)l;
        UINT n = 0;
        for (; a != NULL && n < (UINT)w && (int)n < u->accel_count; ++n) {
            a[n] = u->accel[n];
        }
        return u->accel_count;
    }
    default:
        break;
    }
    return DefWindowProcW(h, msg, w, l);
}

HWND WINAPI CreateUpDownControl(DWORD dwStyle, int x, int y, int cx, int cy, HWND hParent, int nID, HINSTANCE hInst,
                                HWND hBuddy, int nUpper, int nLower, int nPos) {
    HWND h = CreateWindowExW(0, UPDOWN_CLASSW, NULL, dwStyle, x, y, cx, cy, hParent, (HMENU)(UINT_PTR)nID, hInst,
                             NULL);
    if (h == NULL) {
        return NULL;
    }
    if (hBuddy != NULL) {
        SendMessageW(h, UDM_SETBUDDY, (WPARAM)hBuddy, 0);
    }
    SendMessageW(h, UDM_SETRANGE, 0, MAKELONG((WORD)nUpper, (WORD)nLower));
    SendMessageW(h, UDM_SETPOS, 0, MAKELONG((WORD)nPos, 0));
    return h;
}

BOOL cc_register_updown(HINSTANCE instance) {
    WNDCLASSW wc;
    cc_zero(&wc, sizeof wc);
    wc.style = CS_GLOBALCLASS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = ud_proc;
    wc.cbWndExtra = sizeof(void *);
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = UPDOWN_CLASSW;
    return RegisterClassW(&wc) != 0;
}
