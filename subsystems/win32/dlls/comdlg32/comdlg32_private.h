/*
 * comdlg32_private.h -- What the parts of SSW's comdlg32.dll share.
 */
#ifndef SSW_COMDLG32_PRIVATE_H
#define SSW_COMDLG32_PRIVATE_H

#include <windows.h>

/* The DLL's own module: its dialog templates. */
extern HINSTANCE cd_instance;

/* Sets what CommDlgExtendedError answers next. */
void cd_set_error(DWORD error);

#endif
