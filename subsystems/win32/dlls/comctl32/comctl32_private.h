/*
 * comctl32_private.h -- What the parts of comctl32.dll share. Nothing here
 * is exported.
 */
#ifndef SAVANXP_WIN32_COMCTL32_PRIVATE_H
#define SAVANXP_WIN32_COMCTL32_PRIVATE_H

#ifndef SXW_BUILDING_COMCTL32
#define SXW_BUILDING_COMCTL32
#endif
#include <windows.h>
#include <commctrl.h>

__declspec(dllimport) void *WINAPI SxwHeapAllocate(unsigned int size, unsigned int zero);
__declspec(dllimport) int WINAPI SxwHeapFree(void *pointer);

/* comctl32.c: the DLL's own module, whose resources the sheet uses. */
extern HINSTANCE cc_instance;
/* The program's manifest asks for the common controls' version 6, as
 * WordPad's does: Windows XP then gives it comctl32 6, whose measured
 * differences the controls follow (fixtures/toolbar). */
extern int cc_version6;

/* comctl32.c: zeroed memory from the process heap, and zeroing. */
void *cc_alloc(unsigned size);
void cc_free(void *p);
void cc_zero(void *p, unsigned n);

/* status.c, toolbar.c, tooltip.c, tab.c, listview.c, updown.c: the classes
 * comctl32 registers when it loads. */
BOOL cc_register_status(HINSTANCE instance);
BOOL cc_register_toolbar(HINSTANCE instance);
BOOL cc_register_tooltip(HINSTANCE instance);
BOOL cc_register_tab(HINSTANCE instance);
BOOL cc_register_listview(HINSTANCE instance);
BOOL cc_register_updown(HINSTANCE instance);

#endif
