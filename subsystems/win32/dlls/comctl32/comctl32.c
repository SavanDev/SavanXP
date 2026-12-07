/*
 * comctl32.dll -- The common controls (WIN32_WORDPAD_ROADMAP.md, WP8),
 * written here as Windows XP's version 5 draws them, the classic look a
 * program without a manifest gets. The classes are registered when the DLL
 * loads, as Windows XP's are; InitCommonControlsEx only checks its
 * argument. WP8a is the status bar (status.c); WP8b the toolbar
 * (toolbar.c) and the tooltip (tooltip.c). Solitaire calls
 * InitCommonControlsEx and uses no common control: its status bar is a
 * class of its own.
 */
#include "comctl32_private.h"

BOOL WINAPI InitCommonControlsEx(const INITCOMMONCONTROLSEX *picce) {
    return picce != NULL && picce->dwSize == sizeof(INITCOMMONCONTROLSEX);
}

void *cc_alloc(unsigned size) {
    return SxwHeapAllocate(size, 1);
}

void cc_free(void *p) {
    if (p != 0) {
        SxwHeapFree(p);
    }
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        if (!cc_register_status(instance) || !cc_register_toolbar(instance) || !cc_register_tooltip(instance)) {
            return FALSE;
        }
    }
    return TRUE;
}
