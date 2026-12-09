/*
 * comdlg32_private.h -- What the parts of SSW's comdlg32.dll share.
 */
#ifndef SSW_COMDLG32_PRIVATE_H
#define SSW_COMDLG32_PRIVATE_H

#include <windows.h>
#include <commctrl.h>

/* The DLL's own module: its dialog templates. */
extern HINSTANCE cd_instance;

/* Sets what CommDlgExtendedError answers next. */
void cd_set_error(DWORD error);

/* filedlg.c: SHELLDLL_DefView, the window a folder or printer list sits
 * in, registered on first use; and a strip of 16x16 pictures from the
 * DLL's bitmaps (images.py) as a masked image list. */
extern const WCHAR cd_view_class[];
void cd_register_view(void);
HIMAGELIST cd_load_pictures(int id, int count);

#endif
