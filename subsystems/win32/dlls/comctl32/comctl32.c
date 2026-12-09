/*
 * comctl32.dll -- The common controls (WIN32_WORDPAD_ROADMAP.md, WP8),
 * written here as Windows XP's version 5 draws them, the classic look a
 * program without a manifest gets. The classes are registered when the DLL
 * loads, as Windows XP's are; InitCommonControlsEx only checks its
 * argument. WP8a is the status bar (status.c); WP8b the toolbar
 * (toolbar.c) and the tooltip (tooltip.c); WP8c the tab control (tab.c)
 * and the property sheet (propsheet.c); WP8e the list view (listview.c)
 * and the up-down control (updown.c).
 * Solitaire calls
 * InitCommonControlsEx and uses no common control: its status bar is a
 * class of its own.
 */
#include "comctl32_private.h"

HINSTANCE cc_instance;

BOOL WINAPI InitCommonControlsEx(const INITCOMMONCONTROLSEX *picce) {
    return picce != NULL && picce->dwSize == sizeof(INITCOMMONCONTROLSEX);
}

void *cc_alloc(unsigned size) {
    return SxwHeapAllocate(size, 1);
}

void cc_zero(void *p, unsigned n) {
    volatile unsigned char *bytes = p;
    for (unsigned i = 0; i < n; ++i) {
        bytes[i] = 0;
    }
}

void cc_free(void *p) {
    if (p != 0) {
        SxwHeapFree(p);
    }
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        cc_instance = instance;
        if (!cc_register_status(instance) || !cc_register_toolbar(instance) || !cc_register_tooltip(instance) ||
            !cc_register_tab(instance) || !cc_register_listview(instance) || !cc_register_updown(instance)) {
            return FALSE;
        }
    }
    return TRUE;
}
