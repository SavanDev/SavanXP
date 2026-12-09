/*
 * comdlg32.dll -- The common dialogs: Find and Replace (finddlg.c), Font
 * (fontdlg.c), Open and Save As (filedlg.c), Print and Page Setup
 * (printdlg.c), and CommDlgExtendedError here.
 */
#include <windows.h>
#include <commdlg.h>

#include "comdlg32_private.h"

static DWORD g_error;

HINSTANCE cd_instance;

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        cd_instance = instance;
    }
    return TRUE;
}

/* The error of the last dialog that failed; 0 after one that succeeded or
 * was cancelled. Per process here; Windows XP keeps it per thread. */
DWORD WINAPI CommDlgExtendedError(void) {
    return g_error;
}

void cd_set_error(DWORD error) {
    g_error = error;
}
