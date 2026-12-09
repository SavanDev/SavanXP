/*
 * shell.exe -- The WP9 fixture of what WordPad asks of shell32.dll and of
 * msvcrt.dll's calendar (WIN32_WORDPAD_ROADMAP.md, WP9), Microsoft's on
 * Windows XP and SSW's here.
 *
 * It asks SHGetFileInfoW for the display and type names of files of a type
 * no program registers, a file with no extension and a folder, by name
 * alone and from the file, turns fixed times into calendar fields with
 * gmtime, and has mktime bring a day out of range back into its month.
 * What differs from Windows XP by design is not asked: the profile's path,
 * the shell's settings, and ShellExecuteExW, which on XP offers "Open With"
 * for a type no program registers, even without a user interface; nor is
 * anything that depends on the time zone.
 */
#include <windows.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

typedef struct file_info {
    HICON hIcon;
    int iIcon;
    DWORD dwAttributes;
    WCHAR szDisplayName[MAX_PATH];
    WCHAR szTypeName[80];
} file_info;

struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};

#define SHGFI_DISPLAYNAME 0x200u
#define SHGFI_TYPENAME 0x400u
#define SHGFI_USEFILEATTRIBUTES 0x10u

DECLSPEC_IMPORT DWORD_PTR WINAPI SHGetFileInfoW(const WCHAR *path, DWORD attributes, file_info *info, UINT size,
                                                UINT flags);
DECLSPEC_IMPORT struct tm *__cdecl gmtime(const long *t);
DECLSPEC_IMPORT long __cdecl mktime(struct tm *tm);

static void fill(void *p, unsigned size) {
    BYTE *b = (BYTE *)p;
    for (unsigned i = 0; i < size; ++i) {
        b[i] = 0x5a;
    }
}

static void file_info_of(const char *label, const WCHAR *path, DWORD attributes, UINT flags) {
    file_info info;
    fill(&info, sizeof info);
    line("SHGetFileInfoW ");
    say(label);
    say(" -> ");
    const DWORD_PTR got = SHGetFileInfoW(path, attributes, &info, sizeof info, flags | SHGFI_DISPLAYNAME | SHGFI_TYPENAME);
    say_int((long)got);
    if (got == 0) {
        return;
    }
    say(" ");
    say_w(info.szDisplayName);
    say(" ");
    say_w(info.szTypeName);
}

static void files(void) {
    WCHAR folder[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, folder);
    WCHAR path[MAX_PATH];
    int n = 0;
    for (; folder[n] != 0; ++n) {
        path[n] = folder[n];
    }
    if (n > 0 && path[n - 1] != '\\') {
        path[n++] = '\\';
    }
    const WCHAR *k_name = W("Letter.zzq");
    for (int i = 0; k_name[i] != 0; ++i) {
        path[n + i] = k_name[i];
    }
    path[n + 10] = 0;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    CloseHandle(h);
    file_info_of("a file by name", W("C:\\nowhere\\Notes.zzq"), FILE_ATTRIBUTE_NORMAL, SHGFI_USEFILEATTRIBUTES);
    file_info_of("lower case by name", W("C:\\nowhere\\notes.qqz"), FILE_ATTRIBUTE_NORMAL, SHGFI_USEFILEATTRIBUTES);
    file_info_of("no extension by name", W("C:\\nowhere\\README"), FILE_ATTRIBUTE_NORMAL, SHGFI_USEFILEATTRIBUTES);
    file_info_of("a folder by name", W("C:\\nowhere\\Docs"), FILE_ATTRIBUTE_DIRECTORY, SHGFI_USEFILEATTRIBUTES);
    file_info_of("a missing file", W("C:\\nowhere\\Notes.zzq"), 0, 0);
    file_info_of("the file", path, 0, 0);

    DeleteFileW(path);
}

static void calendar(void) {
    static const long k_times[] = {0, 951782400, 998621760, 2147483647};
    for (int i = 0; i < 4; ++i) {
        const struct tm *tm = gmtime(&k_times[i]);
        line("gmtime ");
        say_int(k_times[i]);
        if (tm == NULL) {
            say(" NULL");
            continue;
        }
        say(" ");
        say_int(tm->tm_year + 1900);
        say("-");
        say_int(tm->tm_mon + 1);
        say("-");
        say_int(tm->tm_mday);
        say(" ");
        say_int(tm->tm_hour);
        say(":");
        say_int(tm->tm_min);
        say(":");
        say_int(tm->tm_sec);
        say(" wday ");
        say_int(tm->tm_wday);
        say(" yday ");
        say_int(tm->tm_yday);
        say(" dst ");
        say_int(tm->tm_isdst);
    }
    /* mktime brings fields out of range back into it, whatever the zone. */
    struct tm odd = {0, 0, 12, 31, 1, 101, 0, 0, 0}; /* noon, 31 February 2001 */
    mktime(&odd);
    line("mktime 2001-02-31 -> ");
    say_int(odd.tm_year + 1900);
    say("-");
    say_int(odd.tm_mon + 1);
    say("-");
    say_int(odd.tm_mday);
    say(" wday ");
    say_int(odd.tm_wday);
    say(" yday ");
    say_int(odd.tm_yday);
}

void start(void) {
    say("shell.exe");
    files();
    calendar();
    say("\r\n");
    ExitProcess(0);
}
