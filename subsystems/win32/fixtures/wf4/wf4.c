/*
 * wf4.exe -- The WF4 fixture (WIN32_WINFILE_ROADMAP.md, WF4):
 *   - GetDriveTypeW, GetDiskFreeSpaceExW, IsLFNDriveW (#42), IsNetDrive (#66)
 *   - FindFirstFileExW (standard, basic + large-fetch, limit-to-directories)
 *   - CompareFileTime
 *   - CopyFileExW (progress callback, cancel, quiet, pbCancel, fail-if-exists)
 *     and CopyFileW
 *   - SetFileAttributesW, MoveFileW, DeleteFileW, RemoveDirectoryW
 *   - GetNumberFormatW (default locale, custom NUMBERFMTW, rounding, errors)
 *   - WritePrivateProfileStringW / GetPrivateProfileStringW / GetPrivateProfileIntW
 *   - RegOpenKeyW / RegEnumKeyW
 *   - shlwapi!StrCpyNW and StrRChrW
 *
 * Prints no drive letters, serial numbers, or exact free byte counts so the
 * bytes match on Windows 10 22H2, in win32-harness, and on SavanXP.
 */
#include <windows.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

void *memcpy(void *to, const void *from, unsigned int n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    for (unsigned int i = 0; i < n; ++i) {
        t[i] = f[i];
    }
    return to;
}

static int w_cmp(const WCHAR *a, const WCHAR *b) {
    while (*a != 0 && *a == *b) {
        ++a;
        ++b;
    }
    return (int)*a - (int)*b;
}

static void w_copy(WCHAR *dst, const WCHAR *src, int max_chars) {
    int i = 0;
    while (i + 1 < max_chars && src[i] != 0) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = 0;
}

static void w_cat(WCHAR *dst, const WCHAR *src, int max_chars) {
    int i = 0;
    while (dst[i] != 0 && i + 1 < max_chars) {
        ++i;
    }
    int j = 0;
    while (i + 1 < max_chars && src[j] != 0) {
        dst[i++] = src[j++];
    }
    dst[i] = 0;
}

static int make_file_bytes(const WCHAR *path, unsigned size, unsigned char seed) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    unsigned char buf[1024];
    unsigned left = size;
    unsigned pos = 0;
    while (left > 0) {
        const unsigned chunk = left > sizeof(buf) ? sizeof(buf) : left;
        for (unsigned i = 0; i < chunk; ++i) {
            buf[i] = (unsigned char)((seed + pos + i * 7u) & 0xffu);
        }
        DWORD wrote = 0;
        if (!WriteFile(h, buf, chunk, &wrote, NULL) || wrote != chunk) {
            CloseHandle(h);
            return 0;
        }
        left -= chunk;
        pos += chunk;
    }
    CloseHandle(h);
    return 1;
}

static int files_equal(const WCHAR *a, const WCHAR *b) {
    HANDLE ha = CreateFileW(a, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE hb = CreateFileW(b, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (ha == INVALID_HANDLE_VALUE || hb == INVALID_HANDLE_VALUE) {
        if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
        if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
        return 0;
    }
    unsigned char ba[1024], bb[1024];
    int same = 1;
    for (;;) {
        DWORD ra = 0, rb = 0;
        if (!ReadFile(ha, ba, sizeof(ba), &ra, NULL) || !ReadFile(hb, bb, sizeof(bb), &rb, NULL)) {
            same = 0;
            break;
        }
        if (ra != rb) {
            same = 0;
            break;
        }
        if (ra == 0) {
            break;
        }
        for (DWORD i = 0; i < ra; ++i) {
            if (ba[i] != bb[i]) {
                same = 0;
                break;
            }
        }
        if (!same) {
            break;
        }
    }
    CloseHandle(ha);
    CloseHandle(hb);
    return same;
}

static void test_drives(void) {
    say("drive_type null=");
    say_int((long)GetDriveTypeW(NULL));
    say(" c_slash=");
    say_int((long)GetDriveTypeW(W("C:\\")));
    say(" c_bare=");
    say_int((long)GetDriveTypeW(W("C:")));
    say(" q_slash=");
    say_int((long)GetDriveTypeW(W("Q:\\")));
    say("\n");

    say("lfn null=");
    say_int(IsLFNDriveW(NULL) ? 1 : 0);
    say(" c=");
    say_int(IsLFNDriveW(W("C:\\")) ? 1 : 0);
    say(" q=");
    say_int(IsLFNDriveW(W("Q:\\")) ? 1 : 0);
    say(" net_c=");
    say_int(IsNetDrive(2));
    say("\n");

    ULARGE_INTEGER avail = {0}, total = {0}, free_b = {0};
    BOOL ok1 = GetDiskFreeSpaceExW(NULL, &avail, &total, &free_b);
    say("space null=");
    say_int(ok1 ? 1 : 0);
    say(" valid=");
    say_int((ok1 && total.QuadPart > 0 && avail.QuadPart <= total.QuadPart &&
             free_b.QuadPart <= total.QuadPart && avail.QuadPart > 0)
                ? 1
                : 0);
    WCHAR cwd[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, cwd);
    BOOL ok2 = GetDiskFreeSpaceExW(cwd, &avail, &total, &free_b);
    say(" cwd=");
    say_int(ok2 ? 1 : 0);
    say(" valid=");
    say_int((ok2 && total.QuadPart > 0 && avail.QuadPart <= total.QuadPart &&
             free_b.QuadPart <= total.QuadPart && avail.QuadPart > 0)
                ? 1
                : 0);
    BOOL ok3 = GetDiskFreeSpaceExW(W("Q:\\"), &avail, &total, &free_b);
    say(" q=");
    say_int(ok3 ? 1 : 0);
    say("\n");
}

static void list_sorted(const char *tag, const WCHAR *pattern, FINDEX_INFO_LEVELS level, FINDEX_SEARCH_OPS op,
                        DWORD flags) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern, level, &fd, op, NULL, flags);
    if (h == INVALID_HANDLE_VALUE) {
        say(tag);
        say(" fail=");
        say_int((long)GetLastError());
        say("\n");
        return;
    }
    WCHAR names[16][64];
    DWORD dirs[16];
    DWORD sizes[16];
    int n = 0;
    do {
        if (fd.cFileName[0] == '.' && (fd.cFileName[1] == 0 || (fd.cFileName[1] == '.' && fd.cFileName[2] == 0))) {
            continue;
        }
        if (n < 16) {
            w_copy(names[n], fd.cFileName, 64);
            dirs[n] = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 1 : 0;
            sizes[n] = fd.nFileSizeLow;
            ++n;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
            if (w_cmp(names[i], names[j]) > 0) {
                WCHAR tmp[64];
                w_copy(tmp, names[i], 64);
                w_copy(names[i], names[j], 64);
                w_copy(names[j], tmp, 64);
                DWORD td = dirs[i];
                dirs[i] = dirs[j];
                dirs[j] = td;
                DWORD ts = sizes[i];
                sizes[i] = sizes[j];
                sizes[j] = ts;
            }
        }
    }
    say(tag);
    say(" n=");
    say_int(n);
    for (int i = 0; i < n; ++i) {
        say(" ");
        say_w(names[i]);
        say(dirs[i] ? "/d" : "/f:");
        if (!dirs[i]) {
            say_int((long)sizes[i]);
        }
    }
    say("\n");
}

static int walk_tree(const WCHAR *dir, int budget) {
    if (budget <= 0) {
        return 0;
    }
    WCHAR pat[MAX_PATH];
    w_copy(pat, dir, MAX_PATH);
    w_cat(pat, W("\\*"), MAX_PATH);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    int seen = 0;
    do {
        if (fd.cFileName[0] == '.' && (fd.cFileName[1] == 0 || (fd.cFileName[1] == '.' && fd.cFileName[2] == 0))) {
            continue;
        }
        ++seen;
        if (seen >= budget) {
            break;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            WCHAR sub[MAX_PATH];
            w_copy(sub, dir, MAX_PATH);
            w_cat(sub, W("\\"), MAX_PATH);
            w_cat(sub, fd.cFileName, MAX_PATH);
            seen += walk_tree(sub, budget - seen);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return seen;
}

typedef struct copy_state {
    int calls;
    int stream_switches;
    int chunks;
    int final_eq;
    DWORD mode;
} copy_state;

static DWORD WINAPI progress_cb(LARGE_INTEGER total, LARGE_INTEGER transferred, LARGE_INTEGER stream_size,
                                LARGE_INTEGER stream_tx, DWORD stream_no, DWORD reason, HANDLE src, HANDLE dst,
                                LPVOID data) {
    (void)stream_size;
    (void)stream_tx;
    (void)stream_no;
    (void)src;
    (void)dst;
    copy_state *st = (copy_state *)data;
    ++st->calls;
    if (reason == CALLBACK_STREAM_SWITCH) {
        ++st->stream_switches;
    } else if (reason == CALLBACK_CHUNK_FINISHED) {
        ++st->chunks;
    }
    if (transferred.QuadPart == total.QuadPart) {
        st->final_eq = 1;
    }
    if (st->mode == PROGRESS_CANCEL && reason == CALLBACK_CHUNK_FINISHED) {
        return PROGRESS_CANCEL;
    }
    if (st->mode == PROGRESS_QUIET) {
        return PROGRESS_QUIET;
    }
    return PROGRESS_CONTINUE;
}

static void test_files(void) {
    list_sorted("find_basic", W("wf4_work\\*"), FindExInfoBasic, FindExSearchNameMatch, FIND_FIRST_EX_LARGE_FETCH);
    list_sorted("find_std", W("wf4_work\\*"), FindExInfoStandard, FindExSearchNameMatch, 0);
    list_sorted("find_dirs", W("wf4_work\\*"), FindExInfoBasic, FindExSearchLimitToDirectories, 0);
    WIN32_FIND_DATAW fd;
    HANDLE bad = FindFirstFileExW(W("wf4_work\\*"), (FINDEX_INFO_LEVELS)99, &fd, FindExSearchNameMatch, NULL, 0);
    say("find_bad=");
    say_int(bad == INVALID_HANDLE_VALUE ? 1 : 0);
    say(" err=");
    say_int((long)GetLastError());
    say("\n");

    FILETIME t1 = {10, 1}, t2 = {20, 1}, t3 = {5, 2};
    say("cmp_ft ");
    say_int(CompareFileTime(&t1, &t2));
    say(" ");
    say_int(CompareFileTime(&t1, &t1));
    say(" ");
    say_int(CompareFileTime(&t2, &t1));
    say(" ");
    say_int(CompareFileTime(&t2, &t3));
    say(" ");
    say_int(CompareFileTime(&t3, &t2));
    say("\n");

    copy_state st = {0, 0, 0, 0, PROGRESS_CONTINUE};
    BOOL c1 = CopyFileExW(W("wf4_work\\big.bin"), W("wf4_work\\big_copy.bin"), progress_cb, &st, NULL, 0);
    say("copy_ex ok=");
    say_int(c1 ? 1 : 0);
    say(" eq=");
    say_int(files_equal(W("wf4_work\\big.bin"), W("wf4_work\\big_copy.bin")) ? 1 : 0);
    say(" sw=");
    say_int(st.stream_switches > 0 ? 1 : 0);
    say(" ch=");
    say_int(st.chunks > 0 ? 1 : 0);
    say(" final=");
    say_int(st.final_eq);
    say("\n");

    BOOL c2 = CopyFileExW(W("wf4_work\\big.bin"), W("wf4_work\\big_copy.bin"), NULL, NULL, NULL,
                          COPY_FILE_FAIL_IF_EXISTS);
    say("copy_exists ok=");
    say_int(c2 ? 1 : 0);
    say(" err=");
    say_int((long)GetLastError());
    say("\n");

    copy_state st_cancel = {0, 0, 0, 0, PROGRESS_CANCEL};
    BOOL c3 = CopyFileExW(W("wf4_work\\big.bin"), W("wf4_work\\big_cancel.bin"), progress_cb, &st_cancel, NULL, 0);
    say("copy_cancel ok=");
    say_int(c3 ? 1 : 0);
    say(" err=");
    say_int((long)GetLastError());
    say(" gone=");
    say_int(GetFileAttributesW(W("wf4_work\\big_cancel.bin")) == INVALID_FILE_ATTRIBUTES ? 1 : 0);
    say("\n");

    BOOL pre_cancel = TRUE;
    BOOL c4 = CopyFileExW(W("wf4_work\\big.bin"), W("wf4_work\\big_pre.bin"), NULL, NULL, &pre_cancel, 0);
    say("copy_precancel ok=");
    say_int(c4 ? 1 : 0);
    say(" err=");
    say_int((long)GetLastError());
    say("\n");

    copy_state st_quiet = {0, 0, 0, 0, PROGRESS_QUIET};
    BOOL c5 = CopyFileExW(W("wf4_work\\big.bin"), W("wf4_work\\big_quiet.bin"), progress_cb, &st_quiet, NULL, 0);
    say("copy_quiet ok=");
    say_int(c5 ? 1 : 0);
    say(" calls=");
    say_int(st_quiet.calls);
    say(" eq=");
    say_int(files_equal(W("wf4_work\\big.bin"), W("wf4_work\\big_quiet.bin")) ? 1 : 0);
    say("\n");

    BOOL c6 = CopyFileW(W("wf4_work\\alpha.txt"), W("wf4_work\\alpha2.txt"), TRUE);
    say("copyw ok=");
    say_int(c6 ? 1 : 0);
    say(" eq=");
    say_int(files_equal(W("wf4_work\\alpha.txt"), W("wf4_work\\alpha2.txt")) ? 1 : 0);
    say("\n");

    BOOL a1 = SetFileAttributesW(W("wf4_work\\alpha2.txt"), FILE_ATTRIBUTE_READONLY);
    DWORD attr1 = GetFileAttributesW(W("wf4_work\\alpha2.txt"));
    BOOL a2 = SetFileAttributesW(W("wf4_work\\alpha2.txt"), FILE_ATTRIBUTE_NORMAL);
    DWORD attr2 = GetFileAttributesW(W("wf4_work\\alpha2.txt"));
    BOOL a3 = SetFileAttributesW(W("wf4_work\\missing.txt"), FILE_ATTRIBUTE_READONLY);
    DWORD err3 = GetLastError();
    say("attr ro=");
    say_int((a1 && (attr1 & FILE_ATTRIBUTE_READONLY) != 0) ? 1 : 0);
    say(" norm=");
    say_int((a2 && (attr2 & FILE_ATTRIBUTE_READONLY) == 0) ? 1 : 0);
    say(" miss=");
    say_int(!a3 ? 1 : 0);
    say(" err=");
    say_int((long)err3);
    say("\n");

    BOOL mv = MoveFileW(W("wf4_work\\alpha2.txt"), W("wf4_work\\alpha3.txt"));
    say("move ok=");
    say_int(mv ? 1 : 0);
    say(" old_gone=");
    say_int(GetFileAttributesW(W("wf4_work\\alpha2.txt")) == INVALID_FILE_ATTRIBUTES ? 1 : 0);
    say(" new_ok=");
    say_int(GetFileAttributesW(W("wf4_work\\alpha3.txt")) != INVALID_FILE_ATTRIBUTES ? 1 : 0);
    say("\n");

    /* Silent walk exercises FindFirstFileExW on the current drive without printing host paths. */
    WCHAR root[4] = {0, ':', 0, 0};
    WCHAR cwd[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, cwd);
    root[0] = cwd[0];
    int walked = walk_tree(root, 500);
    say("walk_ok=");
    say_int(walked > 0 ? 1 : 0);
    say("\n");
}

static void say_num(const char *tag, const WCHAR *val, const NUMBERFMTW *fmt) {
    WCHAR out[64];
    out[0] = 0;
    int n = GetNumberFormatW(0x0409, 0, val, fmt, out, 64);
    say(tag);
    say(" n=");
    say_int(n);
    say(" ");
    say_w(out);
    say("\n");
}

static void test_numbers(void) {
    say_num("num_def1", W("1234567.89"), NULL);
    say_num("num_def2", W("-0.5"), NULL);
    say_num("num_def3", W("0"), NULL);
    say_num("num_round", W("9.995"), NULL);

    NUMBERFMTW f;
    f.NumDigits = 0;
    f.LeadingZero = 1;
    f.Grouping = 3;
    f.lpDecimalSep = (LPWSTR)W(".");
    f.lpThousandSep = (LPWSTR)W(",");
    f.NegativeOrder = 1;
    say_num("num_int", W("1234567"), &f);

    f.Grouping = 32;
    say_num("num_g32", W("123456789"), &f);

    f.Grouping = 0;
    say_num("num_g0", W("1234567"), &f);

    f.NumDigits = 2;
    f.LeadingZero = 0;
    say_num("num_lz0", W("0.25"), &f);

    f.LeadingZero = 1;
    for (UINT ord = 0; ord <= 4; ++ord) {
        f.NegativeOrder = ord;
        say("neg");
        say_int((long)ord);
        say_num("", W("-42.5"), &f);
    }

    int need = GetNumberFormatW(0x0409, 0, W("1234.5"), NULL, NULL, 0);
    WCHAR tiny[2];
    int small = GetNumberFormatW(0x0409, 0, W("1234.5"), NULL, tiny, 2);
    DWORD esmall = GetLastError();
    int bad = GetNumberFormatW(0x0409, 0, W("12a3"), NULL, tiny, 2);
    DWORD ebad = GetLastError();
    say("num_edge need=");
    say_int(need);
    say(" small=");
    say_int(small);
    say(" err=");
    say_int((long)esmall);
    say(" bad=");
    say_int(bad);
    say(" err=");
    say_int((long)ebad);
    say("\n");
}

static void test_ini(void) {
    WCHAR path[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, path);
    w_cat(path, W("\\wf4_work\\test.ini"), MAX_PATH);
    WritePrivateProfileStringW(W("General"), W("Name"), W("Winfile"), path);
    WritePrivateProfileStringW(W("General"), W("Count"), W("42"), path);
    WritePrivateProfileStringW(W("Other"), W("Flag"), W("yes"), path);
    WritePrivateProfileStringW(W("General"), W("Count"), W("77"), path);
    WCHAR buf[64];
    GetPrivateProfileStringW(W("General"), W("Name"), W("none"), buf, 64, path);
    UINT count = GetPrivateProfileIntW(W("General"), W("Count"), -1, path);
    say("ini name=");
    say_w(buf);
    say(" count=");
    say_int((long)count);
    WritePrivateProfileStringW(W("General"), W("Name"), NULL, path);
    GetPrivateProfileStringW(W("General"), W("Name"), W("gone"), buf, 64, path);
    say(" after_del=");
    say_w(buf);
    WritePrivateProfileStringW(W("Other"), NULL, NULL, path);
    GetPrivateProfileStringW(W("Other"), W("Flag"), W("gone"), buf, 64, path);
    say(" sec_del=");
    say_w(buf);
    say("\n");
}

static void test_reg(void) {
    HKEY base = NULL, s1 = NULL, s2 = NULL;
    DWORD disp = 0;
    RegCreateKeyExW(HKEY_CURRENT_USER, W("Software\\SavanXP\\Wf4Fixture"), 0, NULL, REG_OPTION_NON_VOLATILE,
                    0x000f003fu, NULL, &base, &disp);
    RegCreateKeyExW(base, W("Beta"), 0, NULL, REG_OPTION_NON_VOLATILE, 0x000f003fu, NULL, &s1, &disp);
    RegCreateKeyExW(base, W("Alpha"), 0, NULL, REG_OPTION_NON_VOLATILE, 0x000f003fu, NULL, &s2, &disp);
    if (s1) RegCloseKey(s1);
    if (s2) RegCloseKey(s2);
    if (base) RegCloseKey(base);

    HKEY opened = NULL;
    LONG ro = RegOpenKeyW(HKEY_CURRENT_USER, W("Software\\SavanXP\\Wf4Fixture"), &opened);
    WCHAR names[4][64];
    int n = 0;
    LONG last = 0;
    if (ro == 0 && opened != NULL) {
        for (DWORD i = 0; i < 4; ++i) {
            WCHAR item[64];
            last = RegEnumKeyW(opened, i, item, 64);
            if (last != 0) {
                break;
            }
            if (n < 4) {
                w_copy(names[n++], item, 64);
            }
        }
        RegCloseKey(opened);
    }
    if (n == 2 && w_cmp(names[0], names[1]) > 0) {
        WCHAR tmp[64];
        w_copy(tmp, names[0], 64);
        w_copy(names[0], names[1], 64);
        w_copy(names[1], tmp, 64);
    }
    say("reg open=");
    say_int(ro);
    say(" n=");
    say_int(n);
    for (int i = 0; i < n; ++i) {
        say(" ");
        say_w(names[i]);
    }
    say(" end=");
    say_int(last);
    say("\n");
}

static void test_shlwapi(void) {
    WCHAR dst[6];
    LPWSTR ret = StrCpyNW(dst, W("HelloWorld"), 6);
    say("strcpyn eq=");
    say_int(ret == dst ? 1 : 0);
    say(" ");
    say_w(dst);
    const WCHAR *s = W("ab/cd/ef");
    LPWSTR r1 = StrRChrW(s, NULL, '/');
    LPWSTR r2 = StrRChrW(s, s + 5, '/');
    LPWSTR r3 = StrRChrW(s, NULL, 'z');
    say(" strrchr=");
    say_int(r1 ? (long)(r1 - s) : -1);
    say(",");
    say_int(r2 ? (long)(r2 - s) : -1);
    say(",");
    say_int(r3 ? (long)(r3 - s) : -1);
    say("\n");
}

void start(void) {
    CreateDirectoryW(W("wf4_work"), NULL);
    CreateDirectoryW(W("wf4_work\\sub"), NULL);
    make_file_bytes(W("wf4_work\\alpha.txt"), 12, 1);
    make_file_bytes(W("wf4_work\\big.bin"), 100000, 3);

    test_drives();
    test_files();
    test_numbers();
    test_ini();
    test_reg();
    test_shlwapi();

    DeleteFileW(W("wf4_work\\alpha.txt"));
    DeleteFileW(W("wf4_work\\alpha3.txt"));
    DeleteFileW(W("wf4_work\\big.bin"));
    DeleteFileW(W("wf4_work\\big_copy.bin"));
    DeleteFileW(W("wf4_work\\big_quiet.bin"));
    DeleteFileW(W("wf4_work\\test.ini"));
    RemoveDirectoryW(W("wf4_work\\sub"));
    RemoveDirectoryW(W("wf4_work"));
    ExitProcess(0);
}
