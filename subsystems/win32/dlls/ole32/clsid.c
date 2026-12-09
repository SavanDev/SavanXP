/*
 * ole32.dll -- class identifiers as text, and the names a class gives itself
 * in the registry (WIN32_WORDPAD_ROADMAP.md, WP9): StringFromGUID2,
 * StringFromCLSID, CLSIDFromString and OleRegGetUserType, as Windows XP's
 * ole32 answers them. WordPad writes its own class identifiers into the
 * registry this way, and MFC names a document's class with them.
 */
#include <windows.h>

typedef unsigned int u32;
typedef long HRESULT;

typedef struct guid {
    DWORD Data1;
    WORD Data2;
    WORD Data3;
    BYTE Data4[8];
} guid;

LPVOID WINAPI CoTaskMemAlloc(SIZE_T cb);
void WINAPI CoTaskMemFree(LPVOID pv);

#define S_OK 0L
#define E_INVALIDARG ((HRESULT)0x80070057L)
#define E_OUTOFMEMORY ((HRESULT)0x8007000EL)
#define CO_E_CLASSSTRING ((HRESULT)0x800401F3L)
#define REGDB_E_READREGDB ((HRESULT)0x80040150L)
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154L)

#define GUID_CHARS 39 /* {xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx} and its end */
#define USERCLASSTYPE_FULL 1u

/* The bytes of a GUID in the order its text shows them, and where each
 * pair of digits goes in that text. */
static void guid_bytes(const guid *g, BYTE out[16]) {
    out[0] = (BYTE)(g->Data1 >> 24);
    out[1] = (BYTE)(g->Data1 >> 16);
    out[2] = (BYTE)(g->Data1 >> 8);
    out[3] = (BYTE)g->Data1;
    out[4] = (BYTE)(g->Data2 >> 8);
    out[5] = (BYTE)g->Data2;
    out[6] = (BYTE)(g->Data3 >> 8);
    out[7] = (BYTE)g->Data3;
    for (int i = 0; i < 8; ++i) {
        out[8 + i] = g->Data4[i];
    }
}

static const unsigned char k_digit_at[16] = {1, 3, 5, 7, 10, 12, 15, 17, 20, 22, 25, 27, 29, 31, 33, 35};

static void format_guid(const guid *g, WCHAR *text) {
    static const char k_hex[] = "0123456789ABCDEF";
    BYTE bytes[16];
    guid_bytes(g, bytes);
    text[0] = '{';
    text[9] = text[14] = text[19] = text[24] = '-';
    text[37] = '}';
    text[38] = 0;
    for (int i = 0; i < 16; ++i) {
        text[k_digit_at[i]] = (WCHAR)k_hex[bytes[i] >> 4];
        text[k_digit_at[i] + 1] = (WCHAR)k_hex[bytes[i] & 15];
    }
}

/* The characters written, its end included, or 0 when they do not fit. */
int WINAPI StringFromGUID2(const void *rguid, LPWSTR lpsz, int cchMax) {
    if (rguid == NULL || lpsz == NULL || cchMax < GUID_CHARS) {
        return 0;
    }
    format_guid((const guid *)rguid, lpsz);
    return GUID_CHARS;
}

HRESULT WINAPI StringFromCLSID(const void *rclsid, LPWSTR *lplpsz) {
    if (lplpsz == NULL) {
        return E_INVALIDARG;
    }
    *lplpsz = (LPWSTR)CoTaskMemAlloc(GUID_CHARS * sizeof(WCHAR));
    if (*lplpsz == NULL) {
        return E_OUTOFMEMORY;
    }
    format_guid((const guid *)rclsid, *lplpsz);
    return S_OK;
}

static int hex_value(WCHAR c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* The braced form only, read field by field as Windows XP reads it: a
 * field is stored once its digits are read, so a text that goes wrong part
 * of the way leaves the fields before it set, and one with something after
 * its closing brace leaves them all (fixtures/ole). A text that does not
 * start with a brace would be a ProgID, and none is registered here
 * (WIN32.md, "The registry"): the class comes back null. A NULL string is
 * the null class; an empty one changes nothing. */
static int read_hex(LPCWSTR text, int at, int digits, DWORD *value) {
    DWORD v = 0;
    for (int i = 0; i < digits; ++i) {
        const int d = hex_value(text[at + i]);
        if (d < 0) {
            return 0;
        }
        v = v << 4 | (DWORD)d;
    }
    *value = v;
    return 1;
}

HRESULT WINAPI CLSIDFromString(LPCWSTR lpsz, void *pclsid) {
    guid *g = (guid *)pclsid;
    if (g == NULL) {
        return E_INVALIDARG;
    }
    if (lpsz == NULL || (lpsz[0] != 0 && lpsz[0] != '{')) {
        BYTE *raw = (BYTE *)g;
        for (u32 i = 0; i < sizeof *g; ++i) {
            raw[i] = 0;
        }
        return lpsz == NULL ? S_OK : CO_E_CLASSSTRING;
    }
    if (lpsz[0] == 0) {
        return CO_E_CLASSSTRING;
    }
    DWORD v = 0;
    if (!read_hex(lpsz, 1, 8, &v)) {
        return CO_E_CLASSSTRING;
    }
    g->Data1 = v;
    if (lpsz[9] != '-' || !read_hex(lpsz, 10, 4, &v)) {
        return CO_E_CLASSSTRING;
    }
    g->Data2 = (WORD)v;
    if (lpsz[14] != '-' || !read_hex(lpsz, 15, 4, &v)) {
        return CO_E_CLASSSTRING;
    }
    g->Data3 = (WORD)v;
    if (lpsz[19] != '-') {
        return CO_E_CLASSSTRING;
    }
    for (int i = 0; i < 8; ++i) {
        if ((i == 2 && lpsz[24] != '-') || !read_hex(lpsz, k_digit_at[8 + i], 2, &v)) {
            return CO_E_CLASSSTRING;
        }
        g->Data4[i] = (BYTE)v;
    }
    return lpsz[37] == '}' && lpsz[38] == 0 ? S_OK : CO_E_CLASSSTRING;
}

/* HKCR\CLSID\{clsid}'s default value for the full name, or its
 * AuxUserType\N's for another form, falling back to the full name, copied
 * into task memory. */
HRESULT WINAPI OleRegGetUserType(const void *clsid, DWORD dwFormOfType, LPWSTR *pszUserType) {
    static const WCHAR k_clsid[] = {'C', 'L', 'S', 'I', 'D', '\\', 0};
    static const WCHAR k_aux[] = {'A', 'u', 'x', 'U', 's', 'e', 'r', 'T', 'y', 'p', 'e', '\\', 0};
    if (pszUserType == NULL) {
        return E_INVALIDARG;
    }
    *pszUserType = NULL;
    if (clsid == NULL) {
        return E_INVALIDARG;
    }
    WCHAR path[6 + GUID_CHARS];
    for (int i = 0; i < 6; ++i) {
        path[i] = k_clsid[i];
    }
    format_guid((const guid *)clsid, path + 6);
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, path, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return REGDB_E_CLASSNOTREG;
    }
    HKEY name_key = key;
    if (dwFormOfType != USERCLASSTYPE_FULL) {
        WCHAR aux[24];
        int n = 0;
        for (; k_aux[n] != 0; ++n) {
            aux[n] = k_aux[n];
        }
        aux[n++] = (WCHAR)('0' + dwFormOfType % 10u);
        aux[n] = 0;
        HKEY form = NULL;
        if (dwFormOfType < 10u && RegOpenKeyExW(key, aux, 0, KEY_READ, &form) == ERROR_SUCCESS) {
            name_key = form;
        }
    }
    DWORD type = 0;
    DWORD size = 0;
    HRESULT hr = REGDB_E_READREGDB;
    if (RegQueryValueExW(name_key, NULL, NULL, &type, NULL, &size) == ERROR_SUCCESS && type == REG_SZ) {
        WCHAR *text = (WCHAR *)CoTaskMemAlloc(size + sizeof(WCHAR));
        if (text == NULL) {
            hr = E_OUTOFMEMORY;
        } else if (RegQueryValueExW(name_key, NULL, NULL, &type, (BYTE *)text, &size) == ERROR_SUCCESS) {
            text[size / sizeof(WCHAR)] = 0;
            *pszUserType = text;
            hr = S_OK;
        } else {
            CoTaskMemFree(text);
        }
    }
    if (name_key != key) {
        RegCloseKey(name_key);
    }
    RegCloseKey(key);
    return hr;
}
