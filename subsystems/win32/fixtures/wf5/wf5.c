/*
 * wf5.exe -- The WF5 fixture (WIN32_WINFILE_ROADMAP.md, WF5):
 *   - Background reader thread posting messages with SwitchToThread() while
 *     the main thread waits in MsgWaitForMultipleObjects(nCount > 0, ...).
 *   - MsgWaitForMultipleObjects timeout, queued-message priority, fWaitAll,
 *     and invalid count (64).
 *   - FindFirstChangeNotificationW, FindNextChangeNotification, and
 *     FindCloseChangeNotification error cases, manual-reset behavior,
 *     re-arming, WaitForMultipleObjects, file create/delete from another
 *     thread, and bWatchSubtree watching a subdirectory.
 *
 * Prints no drive letters or timing values so the output is deterministic on
 * Windows 10 22H2, win32-harness, and SavanXP (--smp 1 and --smp 4).
 */
#include <windows.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

typedef DWORD(WINAPI *THREAD_START)(LPVOID);

DECLSPEC_IMPORT HANDLE WINAPI CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack, THREAD_START start, LPVOID argument,
                                           DWORD flags, LPDWORD id);
DECLSPEC_IMPORT HANDLE WINAPI CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL initial, LPCWSTR name);
DECLSPEC_IMPORT BOOL WINAPI SetEvent(HANDLE event);
DECLSPEC_IMPORT BOOL WINAPI ResetEvent(HANDLE event);
DECLSPEC_IMPORT DWORD WINAPI WaitForSingleObject(HANDLE handle, DWORD milliseconds);
DECLSPEC_IMPORT DWORD WINAPI WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL all, DWORD milliseconds);
DECLSPEC_IMPORT BOOL WINAPI CreateDirectoryW(LPCWSTR path, LPSECURITY_ATTRIBUTES sa);
DECLSPEC_IMPORT BOOL WINAPI RemoveDirectoryW(LPCWSTR path);
DECLSPEC_IMPORT HANDLE WINAPI CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                          DWORD disposition, DWORD flags, HANDLE template_file);
DECLSPEC_IMPORT BOOL WINAPI DeleteFileW(LPCWSTR name);

DECLSPEC_IMPORT ATOM WINAPI RegisterClassW(const WNDCLASSW *wc);
DECLSPEC_IMPORT HWND WINAPI CreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR title, DWORD style, int x, int y, int w,
                                            int h, HWND parent, HMENU menu, HINSTANCE instance, LPVOID param);
DECLSPEC_IMPORT BOOL WINAPI DestroyWindow(HWND hwnd);
DECLSPEC_IMPORT LRESULT WINAPI DefWindowProcW(HWND hwnd, UINT msg, WPARAM w, LPARAM l);
DECLSPEC_IMPORT BOOL WINAPI PostMessageW(HWND hwnd, UINT msg, WPARAM w, LPARAM l);
DECLSPEC_IMPORT BOOL WINAPI PeekMessageW(LPMSG msg, HWND hwnd, UINT first, UINT last, UINT remove);
DECLSPEC_IMPORT LRESULT WINAPI DispatchMessageW(const MSG *msg);

#define WAIT_OBJECT_0 0u
#define INFINITE 0xffffffffu
#define GENERIC_WRITE 0x40000000u
#define CREATE_ALWAYS 2u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define ERROR_INVALID_HANDLE 6u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_DIRECTORY 267u

#define WF5_MSG (WM_USER + 10u)

static HWND g_hwnd;
static HANDLE g_done;
static HANDLE g_go;
static HANDLE g_step_done;
static int g_received[5];
static int g_received_count;

static void say_wait(DWORD result) {
    if (result == WAIT_OBJECT_0) {
        say("object 0");
    } else if (result == WAIT_OBJECT_0 + 1u) {
        say("object 1");
    } else if (result == WAIT_TIMEOUT) {
        say("timeout");
    } else if (result == WAIT_FAILED) {
        say("failed");
    } else {
        say_hex(result);
    }
}

static LRESULT WINAPI msg_wnd_proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WF5_MSG) {
        if (g_received_count < 5) {
            g_received[g_received_count++] = (int)w;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

static DWORD WINAPI poster_thread(LPVOID arg) {
    (void)arg;
    for (int i = 0; i < 5; ++i) {
        PostMessageW(g_hwnd, WF5_MSG, (WPARAM)((i + 1) * 10), 0);
        SwitchToThread();
    }
    SetEvent(g_done);
    return 0;
}

static int make_file(LPCWSTR path, const char *text, DWORD length) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(h, text, length, &written, NULL);
    CloseHandle(h);
    return ok && written == length;
}

static DWORD WINAPI create_file_worker(LPVOID arg) {
    (void)arg;
    WaitForSingleObject(g_go, INFINITE);
    (void)make_file(W("wf5dir\\a.txt"), "hi", 2);
    SetEvent(g_step_done);
    return 0;
}

static DWORD WINAPI delete_file_worker(LPVOID arg) {
    (void)arg;
    WaitForSingleObject(g_go, INFINITE);
    (void)DeleteFileW(W("wf5dir\\a.txt"));
    SetEvent(g_step_done);
    return 0;
}

static DWORD WINAPI create_subfile_worker(LPVOID arg) {
    (void)arg;
    WaitForSingleObject(g_go, INFINITE);
    (void)make_file(W("wf5dir\\sub\\child.txt"), "sub", 3);
    SetEvent(g_step_done);
    return 0;
}

static void test_msg_wait(void) {
    WNDCLASSW wc;
    for (unsigned int i = 0; i < sizeof(wc); ++i) {
        ((unsigned char *)&wc)[i] = 0;
    }
    wc.lpfnWndProc = msg_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = W("Wf5MsgWindow");
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(0, W("Wf5MsgWindow"), W("wf5"), 0, 0, 0, 10, 10, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    g_done = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_received_count = 0;

    line("msgwait timeout");
    say_wait(MsgWaitForMultipleObjects(1, &g_done, FALSE, 30, QS_ALLINPUT));

    line("msgwait invalid count 64");
    DWORD err_res = MsgWaitForMultipleObjects(64, &g_done, FALSE, 0, QS_ALLINPUT);
    DWORD err = GetLastError();
    say_wait(err_res);
    say(" err ");
    say_int((long)err);

    HANDLE thread = CreateThread(NULL, 0, poster_thread, NULL, 0, NULL);
    int saw_done = 0;
    while (!saw_done) {
        DWORD res = MsgWaitForMultipleObjects(1, &g_done, FALSE, 5000, QS_ALLINPUT);
        if (res == WAIT_OBJECT_0) {
            saw_done = 1;
        } else if (res == WAIT_OBJECT_0 + 1u) {
            MSG msg;
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                DispatchMessageW(&msg);
            }
        } else {
            break;
        }
    }
    WaitForSingleObject(thread, 5000);
    CloseHandle(thread);
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        DispatchMessageW(&msg);
    }
    line("msgwait received");
    say_int(g_received_count);
    for (int i = 0; i < g_received_count; ++i) {
        say(" ");
        say_int(g_received[i]);
    }

    /* Priority: queued message matching dwWakeMask beats already-signaled handle. */
    PostMessageW(g_hwnd, WF5_MSG, 99, 0);
    line("msgwait priority");
    say_wait(MsgWaitForMultipleObjects(1, &g_done, FALSE, 0, QS_ALLINPUT));
    line("msgwait waitall both ready");
    say_wait(MsgWaitForMultipleObjects(1, &g_done, TRUE, 0, QS_ALLINPUT));
    ResetEvent(g_done);
    line("msgwait waitall msg only");
    say_wait(MsgWaitForMultipleObjects(1, &g_done, TRUE, 30, QS_ALLINPUT));
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        DispatchMessageW(&msg);
    }

    CloseHandle(g_done);
    DestroyWindow(g_hwnd);
}

static void test_change_notifications(void) {
    (void)DeleteFileW(W("wf5dir\\sub\\child.txt"));
    (void)DeleteFileW(W("wf5dir\\a.txt"));
    (void)DeleteFileW(W("wf5dir\\probe.txt"));
    (void)RemoveDirectoryW(W("wf5dir\\sub"));
    (void)RemoveDirectoryW(W("wf5dir"));

    CreateDirectoryW(W("wf5dir"), NULL);
    CreateDirectoryW(W("wf5dir\\sub"), NULL);
    (void)make_file(W("wf5dir\\probe.txt"), "x", 1);

    SetLastError(0);
    HANDLE bad = FindFirstChangeNotificationW(W("wf5dir\\missing"), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
    line("watch missing");
    say_yes(bad == INVALID_HANDLE_VALUE);
    say(" err ");
    say_int((long)GetLastError());

    SetLastError(0);
    bad = FindFirstChangeNotificationW(W("wf5dir\\probe.txt"), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
    line("watch file");
    say_yes(bad == INVALID_HANDLE_VALUE);
    say(" err ");
    say_int((long)GetLastError());

    SetLastError(0);
    bad = FindFirstChangeNotificationW(W("wf5dir"), FALSE, 0);
    line("watch zero filter");
    say_yes(bad == INVALID_HANDLE_VALUE);
    say(" err ");
    say_int((long)GetLastError());

    g_go = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_step_done = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE never = CreateEventW(NULL, TRUE, FALSE, NULL);

    HANDLE watch = FindFirstChangeNotificationW(W("wf5dir"), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
    line("watch opened");
    say_yes(watch != INVALID_HANDLE_VALUE);

    line("watch initial");
    say_wait(WaitForSingleObject(watch, 0));

    HANDLE t1 = CreateThread(NULL, 0, create_file_worker, NULL, 0, NULL);
    SetEvent(g_go);
    line("watch create");
    say_wait(WaitForSingleObject(watch, 5000));
    WaitForSingleObject(g_step_done, 5000);
    WaitForSingleObject(t1, 5000);
    CloseHandle(t1);

    line("watch manual-reset");
    say_wait(WaitForSingleObject(watch, 0));

    line("watch rearm");
    say_result(FindNextChangeNotification(watch));
    say(" ");
    say_wait(WaitForSingleObject(watch, 50));

    HANDLE t2 = CreateThread(NULL, 0, delete_file_worker, NULL, 0, NULL);
    SetEvent(g_go);
    HANDLE pair[2] = {never, watch};
    line("watch delete waitmany");
    say_wait(WaitForMultipleObjects(2, pair, FALSE, 5000));
    WaitForSingleObject(g_step_done, 5000);
    WaitForSingleObject(t2, 5000);
    CloseHandle(t2);

    line("watch close");
    say_result(FindCloseChangeNotification(watch));
    SetLastError(0);
    line("watch next after close");
    say_result(FindNextChangeNotification(watch));
    SetLastError(0);
    line("watch close after close");
    say_result(FindCloseChangeNotification(watch));

    /* Subtree watch. */
    HANDLE sub_watch = FindFirstChangeNotificationW(W("wf5dir"), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME);
    HANDLE t3 = CreateThread(NULL, 0, create_subfile_worker, NULL, 0, NULL);
    SetEvent(g_go);
    line("watch subtree create");
    say_wait(WaitForSingleObject(sub_watch, 5000));
    WaitForSingleObject(g_step_done, 5000);
    WaitForSingleObject(t3, 5000);
    CloseHandle(t3);
    FindCloseChangeNotification(sub_watch);

    CloseHandle(never);
    CloseHandle(g_step_done);
    CloseHandle(g_go);

    (void)DeleteFileW(W("wf5dir\\sub\\child.txt"));
    (void)DeleteFileW(W("wf5dir\\probe.txt"));
    (void)RemoveDirectoryW(W("wf5dir\\sub"));
    (void)RemoveDirectoryW(W("wf5dir"));
}

void WINAPI start(void) {
    say("wf5");
    test_msg_wait();
    test_change_notifications();
    say("\r\n");
    ExitProcess(0);
}
