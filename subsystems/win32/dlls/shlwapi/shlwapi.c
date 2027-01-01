/*
 * shlwapi.dll -- The path helpers WordPad's start-up uses. The rest of what
 * programs import is declared (declared.txt).
 */
#define SXW_BUILDING_SHLWAPI
#include <windows.h>

/* The file name part of a path: after the last '\\', '/' or ':'. */
LPWSTR WINAPI PathFindFileNameW(LPCWSTR pszPath) {
    if (pszPath == NULL) {
        return NULL;
    }
    LPCWSTR name = pszPath;
    for (LPCWSTR p = pszPath; *p != 0; ++p) {
        if ((*p == '\\' || *p == '/' || *p == ':') && p[1] != 0 && p[1] != '\\' && p[1] != '/') {
            name = p + 1;
        }
    }
    return (LPWSTR)name;
}

LPWSTR WINAPI StrCpyNW(LPWSTR pszDst, LPCWSTR pszSrc, int cchMax) {
    if (pszDst == NULL || cchMax <= 0) {
        return pszDst;
    }
    int i = 0;
    if (pszSrc != NULL) {
        while (i + 1 < cchMax && pszSrc[i] != 0) {
            pszDst[i] = pszSrc[i];
            ++i;
        }
    }
    pszDst[i] = 0;
    return pszDst;
}

LPWSTR WINAPI StrRChrW(LPCWSTR pszStart, LPCWSTR pszEnd, WCHAR wMatch) {
    if (pszStart == NULL) {
        return NULL;
    }
    LPCWSTR found = NULL;
    for (LPCWSTR p = pszStart; (pszEnd == NULL ? *p != 0 : (p < pszEnd && *p != 0)); ++p) {
        if (*p == wMatch) {
            found = p;
        }
    }
    return (LPWSTR)found;
}
