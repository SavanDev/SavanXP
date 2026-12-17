/*
 * msvcrt.dll -- The C runtime functions Solitaire and WordPad use: what a
 * Visual C++ program's start-up code calls, ANSI (sol.exe's
 * WinMainCRTStartup) and Unicode (wordpad.exe's wWinMainCRTStartup), its
 * exit with the functions registered by _onexit and __dllonexit, rand, srand
 * and time. The heap and mem functions are in memory.c, the wide strings in
 * wstring.c, the arithmetic in math.c and the wide printf family in
 * wprintf.c; the rest of what programs import is declared (declared.txt).
 *
 * ucrtbase.dll is built from the same sources, with the Universal CRT's own
 * entry points in ucrt.c (docs/userland/WIN32.md, "The C runtimes").
 */
#include <windows.h>

#include "codepage.h"
#include "sxw_abi.h"

typedef unsigned int u32;
typedef void(__cdecl *_PVFV)(void);
typedef struct {
    int newmode;
} _startupinfo;

__declspec(dllimport) void *WINAPI SxwHeapAllocate(u32 size, u32 zero);
__declspec(dllimport) u32 WINAPI SxwTime(void);

/* ---- Data -------------------------------------------------------------------- */

/* The Pentium FDIV flaw: no processor this runs on has it. */
int _adjust_fdiv = 0;
/* The command line, in the ANSI code page and as UTF-16, set when the DLL
 * attaches. */
char *_acmdln = 0;
WCHAR *_wcmdln = 0;

/* What __wgetmainargs and __getmainargs last produced, for __p___argc,
 * __p___argv and __p___wargv (MFC reads its command line through them). */
static int g_argc;
static char **g_argv;
static WCHAR **g_wargv;

/* Kept for what a later C runtime function may need to know: console or
 * GUI, and the program's _matherr. */
static volatile int g_app_type;
static int g_fmode;   /* _O_TEXT */
static int g_commode; /* no _commode flags */
static int(__cdecl *volatile g_matherr)(void *);
static u32 g_seed = 1;

/* ---- Start-up ------------------------------------------------------------------ */

void __cdecl __set_app_type(int type) {
    g_app_type = type;
}

int *__cdecl __p__fmode(void) {
    return &g_fmode;
}

int *__cdecl __p__commode(void) {
    return &g_commode;
}

/* Kept, never called: nothing here computes a math function that reports an
 * error through _matherr. */
void __cdecl __setusermatherr(int(__cdecl *handler)(void *)) {
    g_matherr = handler;
}

void __cdecl _initterm(_PVFV *begin, _PVFV *end) {
    for (_PVFV *p = begin; p < end; ++p) {
        if (*p != 0) {
            (*p)();
        }
    }
}

/* Splits a command line the way msvcrt.dll does: argv[0] up to the first
 * space, or between quotes with no escapes; then arguments separated by
 * spaces and tabs, where 2n backslashes before a quote give n and toggle
 * quoting, 2n+1 give n and a literal quote, and "" inside quotes is a quote.
 * With out NULL it only counts. Returns the argument count and *chars, the
 * bytes the strings need with their NULs. */
static int split(const char *line, char **argv, char *out, u32 *chars) {
    const char *s = line;
    int argc = 0;
    u32 n = 0;
    /* argv[0] */
    if (argv != 0) {
        argv[argc] = out + n;
    }
    if (*s == '"') {
        ++s;
        while (*s != 0 && *s != '"') {
            if (out != 0) {
                out[n] = *s;
            }
            ++n;
            ++s;
        }
        if (*s == '"') {
            ++s;
        }
    } else {
        while (*s != 0 && *s != ' ' && *s != '\t') {
            if (out != 0) {
                out[n] = *s;
            }
            ++n;
            ++s;
        }
    }
    if (out != 0) {
        out[n] = 0;
    }
    ++n;
    ++argc;
    for (;;) {
        while (*s == ' ' || *s == '\t') {
            ++s;
        }
        if (*s == 0) {
            break;
        }
        if (argv != 0) {
            argv[argc] = out + n;
        }
        int quoted = 0;
        while (*s != 0 && (quoted || (*s != ' ' && *s != '\t'))) {
            u32 slashes = 0;
            while (*s == '\\') {
                ++slashes;
                ++s;
            }
            if (*s == '"') {
                for (u32 i = 0; i < slashes / 2u; ++i) {
                    if (out != 0) {
                        out[n] = '\\';
                    }
                    ++n;
                }
                if ((slashes & 1u) != 0u) {
                    if (out != 0) {
                        out[n] = '"';
                    }
                    ++n;
                    ++s;
                } else if (quoted && s[1] == '"') {
                    if (out != 0) {
                        out[n] = '"';
                    }
                    ++n;
                    s += 2;
                } else {
                    quoted = !quoted;
                    ++s;
                }
            } else {
                for (u32 i = 0; i < slashes; ++i) {
                    if (out != 0) {
                        out[n] = '\\';
                    }
                    ++n;
                }
                if (*s != 0 && (quoted || (*s != ' ' && *s != '\t'))) {
                    if (out != 0) {
                        out[n] = *s;
                    }
                    ++n;
                    ++s;
                }
            }
        }
        if (out != 0) {
            out[n] = 0;
        }
        ++n;
        ++argc;
    }
    *chars = n;
    return argc;
}

/* argc and argv from _acmdln; envp is empty, since there is no environment
 * yet. Wildcards are not expanded: the profile does not ask for it. */
int __cdecl __getmainargs(int *argc, char ***argv, char ***envp, int expand_wildcards,
                          _startupinfo *startup) {
    (void)expand_wildcards;
    (void)startup;
    static char *empty_environment[1] = {0};
    const char *line = _acmdln != 0 ? _acmdln : "";
    u32 chars = 0;
    int count = split(line, 0, 0, &chars);
    char **vector = SxwHeapAllocate((u32)(count + 1) * sizeof(char *) + chars, 0);
    if (vector == 0) {
        *argc = 0;
        *argv = empty_environment;
        *envp = empty_environment;
        return -1;
    }
    char *strings = (char *)(vector + count + 1);
    split(line, vector, strings, &chars);
    vector[count] = 0;
    *argc = g_argc = count;
    *argv = g_argv = vector;
    *envp = empty_environment;
    return 0;
}

/* The wide twin of split(): the same rules over UTF-16. */
static int split_wide(const WCHAR *line, WCHAR **argv, WCHAR *out, u32 *chars) {
    const WCHAR *s = line;
    int argc = 0;
    u32 n = 0;
    if (argv != 0) {
        argv[argc] = out + n;
    }
    if (*s == '"') {
        ++s;
        while (*s != 0 && *s != '"') {
            if (out != 0) {
                out[n] = *s;
            }
            ++n;
            ++s;
        }
        if (*s == '"') {
            ++s;
        }
    } else {
        while (*s != 0 && *s != ' ' && *s != '\t') {
            if (out != 0) {
                out[n] = *s;
            }
            ++n;
            ++s;
        }
    }
    if (out != 0) {
        out[n] = 0;
    }
    ++n;
    ++argc;
    for (;;) {
        while (*s == ' ' || *s == '\t') {
            ++s;
        }
        if (*s == 0) {
            break;
        }
        if (argv != 0) {
            argv[argc] = out + n;
        }
        int quoted = 0;
        while (*s != 0 && (quoted || (*s != ' ' && *s != '\t'))) {
            u32 slashes = 0;
            while (*s == '\\') {
                ++slashes;
                ++s;
            }
            if (*s == '"') {
                for (u32 i = 0; i < slashes / 2u; ++i) {
                    if (out != 0) {
                        out[n] = '\\';
                    }
                    ++n;
                }
                if ((slashes & 1u) != 0u) {
                    if (out != 0) {
                        out[n] = '"';
                    }
                    ++n;
                    ++s;
                } else if (quoted && s[1] == '"') {
                    if (out != 0) {
                        out[n] = '"';
                    }
                    ++n;
                    s += 2;
                } else {
                    quoted = !quoted;
                    ++s;
                }
            } else {
                for (u32 i = 0; i < slashes; ++i) {
                    if (out != 0) {
                        out[n] = '\\';
                    }
                    ++n;
                }
                if (*s != 0 && (quoted || (*s != ' ' && *s != '\t'))) {
                    if (out != 0) {
                        out[n] = *s;
                    }
                    ++n;
                    ++s;
                }
            }
        }
        if (out != 0) {
            out[n] = 0;
        }
        ++n;
        ++argc;
    }
    *chars = n;
    return argc;
}

/* argc and argv from _wcmdln, as __getmainargs does from _acmdln. */
int __cdecl __wgetmainargs(int *argc, WCHAR ***argv, WCHAR ***envp, int expand_wildcards,
                           _startupinfo *startup) {
    (void)expand_wildcards;
    (void)startup;
    static WCHAR *empty_environment[1] = {0};
    static const WCHAR empty_line[1] = {0};
    const WCHAR *line = _wcmdln != 0 ? _wcmdln : empty_line;
    u32 chars = 0;
    int count = split_wide(line, 0, 0, &chars);
    WCHAR **vector = SxwHeapAllocate((u32)(count + 1) * sizeof(WCHAR *) + chars * sizeof(WCHAR), 0);
    if (vector == 0) {
        *argc = 0;
        *argv = empty_environment;
        *envp = empty_environment;
        return -1;
    }
    WCHAR *strings = (WCHAR *)(vector + count + 1);
    split_wide(line, vector, strings, &chars);
    vector[count] = 0;
    *argc = g_argc = count;
    *argv = g_wargv = vector;
    *envp = empty_environment;
    return 0;
}

int *__cdecl __p___argc(void) {
    return &g_argc;
}

char ***__cdecl __p___argv(void) {
    return &g_argv;
}

WCHAR ***__cdecl __p___wargv(void) {
    return &g_wargv;
}

/* Only the C locale: the answer to any query or request. Nothing here
 * formats or classifies by locale. */
char *__cdecl setlocale(int category, const char *locale) {
    (void)category;
    (void)locale;
    static char c_locale[] = "C";
    return c_locale;
}

/* ---- Floating point ------------------------------------------------------------ */

#define MCW_EM 0x0008001fu
#define MCW_IC 0x00040000u
#define MCW_RC 0x00000300u
#define MCW_PC 0x00030000u

/* x87 control word <-> _controlfp's word. Exception masks map bit for bit
 * (invalid, denormal, zero divide, overflow, underflow, inexact); rounding
 * keeps its order; precision 24/53/64 is _PC_24/_PC_53/_PC_64; infinity
 * control is _IC_AFFINE. */
static u32 from_x87(unsigned short cw) {
    u32 v = 0;
    if (cw & 0x01) v |= 0x10u;      /* _EM_INVALID */
    if (cw & 0x02) v |= 0x80000u;   /* _EM_DENORMAL */
    if (cw & 0x04) v |= 0x08u;      /* _EM_ZERODIVIDE */
    if (cw & 0x08) v |= 0x04u;      /* _EM_OVERFLOW */
    if (cw & 0x10) v |= 0x02u;      /* _EM_UNDERFLOW */
    if (cw & 0x20) v |= 0x01u;      /* _EM_INEXACT */
    v |= (u32)((cw >> 10) & 3u) << 8; /* _RC_* */
    switch ((cw >> 8) & 3u) {
    case 0: v |= 0x20000u; break;   /* _PC_24 */
    case 2: v |= 0x10000u; break;   /* _PC_53 */
    default: break;                 /* _PC_64 */
    }
    if (cw & 0x1000) v |= 0x40000u; /* _IC_AFFINE */
    return v;
}

static unsigned short to_x87(u32 v, unsigned short cw) {
    cw &= (unsigned short)~0x1f3fu;
    if (v & 0x10u) cw |= 0x01;
    if (v & 0x80000u) cw |= 0x02;
    if (v & 0x08u) cw |= 0x04;
    if (v & 0x04u) cw |= 0x08;
    if (v & 0x02u) cw |= 0x10;
    if (v & 0x01u) cw |= 0x20;
    cw |= (unsigned short)(((v >> 8) & 3u) << 10);
    switch (v & MCW_PC) {
    case 0x20000u: break;                /* 24 */
    case 0x10000u: cw |= 0x200; break;   /* 53 */
    default: cw |= 0x300; break;         /* 64 */
    }
    if (v & 0x40000u) cw |= 0x1000;
    return cw;
}

unsigned int __cdecl _controlfp(unsigned int new_value, unsigned int mask) {
    unsigned short cw;
    __asm__ volatile("fnstcw %0" : "=m"(cw));
    mask &= MCW_EM | MCW_IC | MCW_RC | MCW_PC;
    if (mask != 0u) {
        u32 current = from_x87(cw);
        current = (current & ~mask) | (new_value & mask);
        cw = to_x87(current, cw);
        __asm__ volatile("fldcw %0" : : "m"(cw));
    }
    return from_x87(cw);
}

/* ---- Exit ----------------------------------------------------------------------- */
/*
 * The program's exit functions (_onexit; a C++ program's static destructors)
 * run in reverse order on exit and _cexit; a DLL keeps its own table through
 * __dllonexit and runs it from its DllMain. There is no stdio to flush.
 */

void *__cdecl malloc(unsigned int size);
void *__cdecl realloc(void *block, unsigned int size);

static _PVFV *g_onexit_begin;
static _PVFV *g_onexit_end;

/* Appends function to the table [*begin, *end), growing it on the heap. */
static int append_exit_function(_PVFV function, _PVFV **begin, _PVFV **end) {
    u32 count = *begin != 0 ? (u32)(*end - *begin) : 0u;
    _PVFV *table = realloc(*begin, (count + 1u) * sizeof(_PVFV));
    if (table == 0) {
        return 0;
    }
    table[count] = function;
    *begin = table;
    *end = table + count + 1u;
    return 1;
}

_PVFV __cdecl _onexit(_PVFV function) {
    return append_exit_function(function, &g_onexit_begin, &g_onexit_end) ? function : 0;
}

_PVFV __cdecl __dllonexit(_PVFV function, _PVFV **begin, _PVFV **end) {
    return append_exit_function(function, begin, end) ? function : 0;
}

/* The UCRT's thread-local destructors of the main thread
 * (_register_thread_local_exe_atexit_callback): run once, before the exit
 * functions. Never set in msvcrt.dll. */
static void(WINAPI *g_thread_local_exit)(void *, DWORD, void *);

void sxw_crt_set_thread_local_exit(void(WINAPI *callback)(void *, DWORD, void *)) {
    g_thread_local_exit = callback;
}

static void run_exit_functions(void) {
    void(WINAPI *thread_local_exit)(void *, DWORD, void *) = g_thread_local_exit;
    if (thread_local_exit != 0) {
        g_thread_local_exit = 0;
        thread_local_exit(0, DLL_PROCESS_DETACH, 0);
    }
    while (g_onexit_end != 0 && g_onexit_end > g_onexit_begin) {
        _PVFV function = *--g_onexit_end;
        if (function != 0) {
            function();
        }
    }
}

void __cdecl _cexit(void) {
    run_exit_functions();
}

void __cdecl _c_exit(void) {
}

__declspec(noreturn) void __cdecl exit(int status) {
    run_exit_functions();
    ExitProcess((unsigned int)status);
}

__declspec(noreturn) void __cdecl _exit(int status) {
    ExitProcess((unsigned int)status);
}

/* ---- Abnormal termination --------------------------------------------------------- */

__declspec(dllimport) u32 WINAPI SxwService(u32 service, const u32 *arguments);

static __declspec(noreturn) void die(const char *message, unsigned int status) {
    u32 n = 0;
    while (message[n] != 0) {
        ++n;
    }
    u32 arguments[2] = {(u32)message, n};
    SxwService(SXW_SVC_DEBUG_OUTPUT, arguments);
    ExitProcess(status);
}

/* "abnormal program termination", status 3, without the message box. */
__declspec(noreturn) void __cdecl abort(void) {
    die("msvcrt: abnormal program termination", 3);
}

/* R6025: a pure virtual function was called. */
void __cdecl _purecall(void) {
    die("msvcrt: R6025 pure virtual function call", 255);
}

/* std::terminate(), with no handler set: abort. */
__asm__(".text\n.globl \"?terminate@@YAXXZ\"\n\"?terminate@@YAXXZ\":\n\tjmp _abort\n");

/* type_info::~type_info(), __thiscall with no arguments. The undecorated
 * name a type_info may cache is not kept here, so there is nothing to free. */
__asm__(".text\n.globl \"??1type_info@@UAE@XZ\"\n\"??1type_info@@UAE@XZ\":\n\tret\n");

/* ---- rand, srand, time ---------------------------------------------------------- */

/* Microsoft's generator, so a seed deals the same cards as on Windows. */
int __cdecl rand(void) {
    g_seed = g_seed * 214013u + 2531011u;
    return (int)((g_seed >> 16) & 0x7fffu);
}

void __cdecl srand(unsigned int seed) {
    g_seed = seed;
}

/* time_t is 32 bits in msvcrt.dll. */
long __cdecl time(long *out) {
    long now = (long)SxwTime();
    if (out != 0) {
        *out = now;
    }
    return now;
}

/* ---- The calendar: gmtime, localtime, mktime --------------------------------------- */

/* msvcrt.dll's struct tm, and the one each of gmtime and localtime hands
 * back, overwritten by the next call as there. Local time is kernel32's
 * (its time zone, docs/userland/WIN32.md); a time before 1970 or past
 * 2038 is out of a 32-bit time_t's range, which msvcrt.dll refuses. */
struct tm {
    int tm_sec;
    int tm_min;
    int tm_hour;
    int tm_mday;
    int tm_mon;
    int tm_year;
    int tm_wday;
    int tm_yday;
    int tm_isdst;
};

#define UNIX_EPOCH_SECONDS 11644473600LL /* 1601-01-01 to 1970-01-01 */

static struct tm g_tm;

static int is_leap(int year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

/* Days from 1970-01-01 to the given date, month 1 to 12, year 1601 on. In
 * 32-bit arithmetic: there is no __alldiv here. */
static int days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    const int era = y / 400;
    const int yoe = y - era * 400;
    const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static FILETIME filetime_of(long long seconds) {
    const unsigned long long ticks = (unsigned long long)(seconds + UNIX_EPOCH_SECONDS) * 10000000ull;
    FILETIME ft = {(DWORD)ticks, (DWORD)(ticks >> 32)};
    return ft;
}

/* Seconds since 1970 of a FILETIME, the 64-by-32 division done by hand. */
static long long seconds_of(const FILETIME *ft) {
    const unsigned long long ticks = (unsigned long long)ft->dwHighDateTime << 32 | ft->dwLowDateTime;
    unsigned long long quotient = 0;
    unsigned long long rest = 0;
    for (int bit = 63; bit >= 0; --bit) {
        rest = (rest << 1) | ((ticks >> bit) & 1u);
        if (rest >= 10000000ull) {
            rest -= 10000000ull;
            quotient |= 1ull << bit;
        }
    }
    return (long long)quotient - UNIX_EPOCH_SECONDS;
}

static void fill_tm(struct tm *tm, const FILETIME *ft, int isdst) {
    SYSTEMTIME st;
    FileTimeToSystemTime(ft, &st);
    static const short k_before[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    tm->tm_sec = st.wSecond;
    tm->tm_min = st.wMinute;
    tm->tm_hour = st.wHour;
    tm->tm_mday = st.wDay;
    tm->tm_mon = st.wMonth - 1;
    tm->tm_year = st.wYear - 1900;
    tm->tm_wday = st.wDayOfWeek;
    tm->tm_yday = k_before[st.wMonth - 1] + st.wDay - 1 + (st.wMonth > 2 && is_leap(st.wYear));
    tm->tm_isdst = isdst;
}

/* Whether local time differs from UTC by more than the standard bias. */
static int daylight_at(const FILETIME *utc, const FILETIME *local) {
    TIME_ZONE_INFORMATION tz;
    if (GetTimeZoneInformation(&tz) == 0xffffffffu) {
        return 0;
    }
    return seconds_of(local) - seconds_of(utc) != -(long long)tz.Bias * 60;
}

struct tm *__cdecl gmtime(const long *t) {
    if (t == 0 || *t < 0) {
        return 0;
    }
    const FILETIME ft = filetime_of(*t);
    fill_tm(&g_tm, &ft, 0);
    return &g_tm;
}

struct tm *__cdecl localtime(const long *t) {
    if (t == 0 || *t < 0) {
        return 0;
    }
    const FILETIME utc = filetime_of(*t);
    FILETIME local;
    FileTimeToLocalFileTime(&utc, &local);
    fill_tm(&g_tm, &local, daylight_at(&utc, &local));
    return &g_tm;
}

/* The fields may be out of range; the result is normalized into them, as
 * the C library does. */
long __cdecl mktime(struct tm *tm) {
    if (tm == 0) {
        return -1;
    }
    if (tm->tm_year < -299 || tm->tm_year > 1100) {
        return -1;
    }
    int year = 1900 + tm->tm_year + tm->tm_mon / 12;
    int month = tm->tm_mon % 12;
    if (month < 0) {
        month += 12;
        --year;
    }
    const long long local = ((long long)days_from_civil(year, month + 1, 1) + tm->tm_mday - 1) * 86400LL +
                            tm->tm_hour * 3600LL + tm->tm_min * 60LL + tm->tm_sec;
    const FILETIME local_ft = filetime_of(local);
    FILETIME utc_ft;
    LocalFileTimeToFileTime(&local_ft, &utc_ft);
    const long long utc = seconds_of(&utc_ft);
    if (local < 0 || utc < 0 || utc > 0x7fffffffLL) {
        return -1;
    }
    fill_tm(tm, &local_ft, daylight_at(&utc_ft, &local_ft));
    return (long)utc;
}

/* ---- Attach ---------------------------------------------------------------------- */

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)instance;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        const WCHAR *wide = GetCommandLineW();
        int n = lstrlenW(wide);
        _acmdln = SxwHeapAllocate((u32)n + 1u, 0);
        if (_acmdln == 0) {
            return FALSE;
        }
        for (int i = 0; i < n; ++i) {
            _acmdln[i] = (char)sxw_wide_to_ansi(wide[i]);
        }
        _acmdln[n] = 0;
        _wcmdln = SxwHeapAllocate(((u32)n + 1u) * sizeof(WCHAR), 0);
        if (_wcmdln == 0) {
            return FALSE;
        }
        for (int i = 0; i <= n; ++i) {
            _wcmdln[i] = wide[i];
        }
    }
    return TRUE;
}

/* ---- Threads ---------------------------------------------------------------------- */

typedef unsigned(__stdcall *begin_start)(void *argument);

typedef struct begun {
    begin_start start;
    void *argument;
} begun;

__declspec(dllimport) int WINAPI SxwHeapFree(void *pointer);
__declspec(dllimport) HANDLE WINAPI CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack,
                                                 DWORD(WINAPI *start)(LPVOID), LPVOID argument, DWORD flags,
                                                 LPDWORD id);
__declspec(dllimport) __declspec(noreturn) void WINAPI ExitThread(DWORD code);

/* The C runtime keeps no data per thread here, so a thread it starts is a
 * kernel32 thread whose function's result is its exit code. */
static DWORD WINAPI begun_thread(LPVOID parameter) {
    begun what = *(begun *)parameter;
    SxwHeapFree(parameter);
    ExitThread(what.start(what.argument));
}

unsigned long __cdecl _beginthreadex(void *security, unsigned stack_size, begin_start start, void *argument,
                                     unsigned flags, unsigned *thread_id) {
    if (start == 0) {
        return 0;
    }
    begun *what = SxwHeapAllocate(sizeof(begun), 0);
    if (what == 0) {
        return 0;
    }
    what->start = start;
    what->argument = argument;
    HANDLE thread = CreateThread(security, stack_size, begun_thread, what, flags, (LPDWORD)thread_id);
    if (thread == NULL) {
        SxwHeapFree(what);
    }
    return (unsigned long)thread;
}

void __cdecl _endthreadex(unsigned code) {
    ExitThread(code);
}
