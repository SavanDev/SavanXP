/*
 * shell32.dll -- what WordPad and MFC ask the shell about files and folders
 * (WIN32_WORDPAD_ROADMAP.md, WP9): the user's documents folder, the shell's
 * settings, a file's display name and type, and opening a document with
 * another program, which SavanXP cannot do for a Win32 program yet.
 *
 * SavanXP's shell is Files: the documents folder is the user's profile
 * folder (docs/desktop/FILES.md, "The user's folder"), and file names are
 * shown with their extensions, so SHGetSettings says so and a display name
 * keeps its extension. No file type is registered (WIN32.md, "The
 * registry"), so a type is named as Windows names an unregistered one.
 */
#define SXW_BUILDING_SHELL32
#include <windows.h>

#include "sxw_abi.h"

typedef unsigned int u32;

__declspec(dllimport) u32 WINAPI SxwService(u32 service, const u32 *arguments);

#define CSIDL_PERSONAL 0x0005
#define CSIDL_FLAG_MASK 0xff00

/* The user's documents; no other folder is known. Never created: the
 * profile folder is there or there is none. */
BOOL WINAPI SHGetSpecialFolderPathW(HWND hwndOwner, LPWSTR lpszPath, int nFolder, BOOL fCreate) {
    (void)hwndOwner;
    (void)fCreate;
    if (lpszPath == NULL || (nFolder & ~CSIDL_FLAG_MASK) != CSIDL_PERSONAL) {
        return FALSE;
    }
    const u32 arguments[2] = {(u32)lpszPath, MAX_PATH};
    return SxwService(SXW_SVC_PROFILE, arguments) != 0u;
}

/* SHELLFLAGSTATE's bits, in its order, and the SSF_* masks that ask for
 * them. */
static const struct {
    DWORD mask;
    DWORD bit;
    int on;
} k_settings[] = {
    {0x00000001u, 1u << 0, 0},  /* SSF_SHOWALLOBJECTS: hidden files are hidden */
    {0x00000002u, 1u << 1, 1},  /* SSF_SHOWEXTENSIONS: Files shows them */
    {0x00008000u, 1u << 2, 0},  /* SSF_NOCONFIRMRECYCLE */
    {0x00000020u, 1u << 3, 0},  /* SSF_SHOWSYSFILES */
    {0x00000008u, 1u << 4, 1},  /* SSF_SHOWCOMPCOLOR, Windows XP's default */
    {0x00000080u, 1u << 5, 1},  /* SSF_DOUBLECLICKINWEBVIEW: Files opens on a double click */
    {0x00000200u, 1u << 6, 0},  /* SSF_DESKTOPHTML */
    {0x00000400u, 1u << 7, 0},  /* SSF_WIN95CLASSIC */
    {0x00000800u, 1u << 8, 0},  /* SSF_DONTPRETTYPATH */
    {0x00000100u, 1u << 9, 0},  /* SSF_SHOWATTRIBCOL */
    {0x00001000u, 1u << 10, 0}, /* SSF_MAPNETDRVBUTTON */
    {0x00002000u, 1u << 11, 1}, /* SSF_SHOWINFOTIP, Windows XP's default */
    {0x00004000u, 1u << 12, 0}, /* SSF_HIDEICONS */
};

/* Only the asked-for bits are written; the rest of the structure is left
 * as the caller had it, as Windows leaves it. */
void WINAPI SHGetSettings(LPVOID lpsfs, DWORD dwMask) {
    if (lpsfs == NULL) {
        return;
    }
    DWORD *flags = (DWORD *)lpsfs;
    for (u32 i = 0; i < sizeof k_settings / sizeof k_settings[0]; ++i) {
        if ((dwMask & k_settings[i].mask) != 0u) {
            *flags = k_settings[i].on ? *flags | k_settings[i].bit : *flags & ~k_settings[i].bit;
        }
    }
}

typedef struct shfileinfo {
    HICON hIcon;
    int iIcon;
    DWORD dwAttributes;
    WCHAR szDisplayName[MAX_PATH];
    WCHAR szTypeName[80];
} shfileinfo;

#define SHGFI_ICON 0x00000100u
#define SHGFI_DISPLAYNAME 0x00000200u
#define SHGFI_TYPENAME 0x00000400u
#define SHGFI_USEFILEATTRIBUTES 0x00000010u

static void copy_text(WCHAR *to, int capacity, const WCHAR *from, int length) {
    int n = 0;
    for (; n < length && n + 1 < capacity && from[n] != 0; ++n) {
        to[n] = from[n];
    }
    to[n] = 0;
}

/* Windows' name for a type no program registered: "TXT File" for .txt,
 * "File" without an extension, "File Folder" for a folder. */
static void type_name(WCHAR *out, const WCHAR *name, DWORD attributes) {
    static const WCHAR k_file[] = {'F', 'i', 'l', 'e', 0};
    static const WCHAR k_folder[] = {'F', 'i', 'l', 'e', ' ', 'F', 'o', 'l', 'd', 'e', 'r', 0};
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        copy_text(out, 80, k_folder, 80);
        return;
    }
    const WCHAR *dot = NULL;
    for (const WCHAR *c = name; *c != 0; ++c) {
        if (*c == '.') {
            dot = c;
        }
    }
    int n = 0;
    if (dot != NULL && dot[1] != 0) {
        for (const WCHAR *c = dot + 1; *c != 0 && n < 60; ++c) {
            out[n++] = *c >= 'a' && *c <= 'z' ? (WCHAR)(*c - 'a' + 'A') : *c;
        }
        out[n++] = ' ';
    }
    copy_text(out + n, 80 - n, k_file, 80);
}

/* A file's display name (its last part, extension kept) and its type. No
 * icons: the shell's image lists are not here. 0 when the file is missing
 * and its attributes were not given. */
DWORD_PTR WINAPI SHGetFileInfoW(LPCWSTR pszPath, DWORD dwFileAttributes, void *psfi, UINT cbFileInfo, UINT uFlags) {
    shfileinfo *info = (shfileinfo *)psfi;
    if (pszPath == NULL) {
        return 0;
    }
    DWORD attributes = dwFileAttributes;
    if ((uFlags & SHGFI_USEFILEATTRIBUTES) == 0u) {
        attributes = GetFileAttributesW(pszPath);
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            return 0;
        }
    }
    if (info == NULL || cbFileInfo < sizeof *info) {
        return 1;
    }
    const WCHAR *name = pszPath;
    for (const WCHAR *c = pszPath; *c != 0; ++c) {
        if ((*c == '\\' || *c == '/') && c[1] != 0) {
            name = c + 1;
        }
    }
    if ((uFlags & SHGFI_ICON) != 0u) {
        info->hIcon = NULL;
        info->iIcon = 0;
    }
    if ((uFlags & SHGFI_DISPLAYNAME) != 0u) {
        int length = 0;
        while (name[length] != 0 && name[length] != '\\' && name[length] != '/') {
            ++length;
        }
        copy_text(info->szDisplayName, MAX_PATH, name, length);
    }
    if ((uFlags & SHGFI_TYPENAME) != 0u) {
        type_name(info->szTypeName, name, attributes);
    }
    return 1;
}

typedef struct shellexecuteinfo {
    DWORD cbSize;
    DWORD fMask;
    HWND hwnd;
    LPCWSTR lpVerb;
    LPCWSTR lpFile;
    LPCWSTR lpParameters;
    LPCWSTR lpDirectory;
    int nShow;
    HINSTANCE hInstApp;
} shellexecuteinfo;

#define SE_ERR_NOASSOC 31
#define ERROR_NO_ASSOCIATION 1155u

/* A Win32 program cannot start another program on SavanXP yet, so no file
 * has a program to open it: Windows' answer for an unassociated file. */
BOOL WINAPI ShellExecuteExW(LPVOID lpExecInfo) {
    shellexecuteinfo *info = (shellexecuteinfo *)lpExecInfo;
    if (info == NULL || info->cbSize < sizeof *info) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    info->hInstApp = (HINSTANCE)SE_ERR_NOASSOC;
    SetLastError(ERROR_NO_ASSOCIATION);
    return FALSE;
}

/* No icon is read from files. */
HICON WINAPI ExtractIconW(HINSTANCE hInst, LPCWSTR lpszExeFileName, UINT nIconIndex) {
    (void)hInst;
    (void)lpszExeFileName;
    (void)nIconIndex;
    return NULL;
}
