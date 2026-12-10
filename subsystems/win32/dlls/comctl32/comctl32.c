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
int cc_version6;

/* Whether text[0..n) holds word. */
static const char *find_in(const char *text, DWORD n, const char *word) {
    for (DWORD i = 0; i < n; ++i) {
        DWORD k = 0;
        while (word[k] != 0 && i + k < n && text[i + k] == word[k]) {
            ++k;
        }
        if (word[k] == 0) {
            return text + i;
        }
    }
    return 0;
}

/* The program's manifest (RT_MANIFEST 1) depends on
 * Microsoft.Windows.Common-Controls version 6. */
static int asks_version6(void) {
    HMODULE program = GetModuleHandleW(NULL);
    HRSRC found = FindResourceW(program, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(24));
    if (found == NULL) {
        return 0;
    }
    const DWORD n = SizeofResource(program, found);
    const char *text = (const char *)LockResource(LoadResource(program, found));
    if (text == 0) {
        return 0;
    }
    const char *name = find_in(text, n, "Microsoft.Windows.Common-Controls");
    if (name == 0) {
        return 0;
    }
    const char *version = find_in(name, n - (DWORD)(name - text), "version=\"6.");
    const char *end = find_in(name, n - (DWORD)(name - text), "/>");
    return version != 0 && (end == 0 || version < end);
}

BOOL WINAPI InitCommonControlsEx(const INITCOMMONCONTROLSEX *picce) {
    return picce != NULL && picce->dwSize == sizeof(INITCOMMONCONTROLSEX);
}

/* The older call, which only makes sure the DLL is loaded. */
void WINAPI InitCommonControls(void) {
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

typedef struct {
    DWORD cbSize;
    DWORD dwMajorVersion;
    DWORD dwMinorVersion;
    DWORD dwBuildNumber;
    DWORD dwPlatformID;
} cc_dll_version;

/* Windows XP's answer: 5.82, or 6.0 to a program whose manifest asks for
 * it, build 2600 on the NT platform (fixtures/toolbar). MFC reads it to
 * choose how to lay out its bars. */
LONG WINAPI DllGetVersion(cc_dll_version *info) {
    if (info == 0 || info->cbSize < sizeof *info) {
        return (LONG)0x80070057L; /* E_INVALIDARG */
    }
    info->dwMajorVersion = cc_version6 ? 6 : 5;
    info->dwMinorVersion = cc_version6 ? 0 : 82;
    info->dwBuildNumber = 2600;
    info->dwPlatformID = 2; /* DLLVER_PLATFORM_NT */
    return 0; /* S_OK */
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        cc_instance = instance;
        cc_version6 = asks_version6();
        if (!cc_register_status(instance) || !cc_register_toolbar(instance) || !cc_register_tooltip(instance) ||
            !cc_register_tab(instance) || !cc_register_listview(instance) || !cc_register_updown(instance)) {
            return FALSE;
        }
    }
    return TRUE;
}
