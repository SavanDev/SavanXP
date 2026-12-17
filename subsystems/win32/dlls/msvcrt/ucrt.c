/*
 * ucrt.c -- The Universal CRT's own entry points (ucrtbase.dll), over the
 * state and functions the rest of this directory keeps for msvcrt.dll:
 * the start-up and exit of a program built with Visual Studio 2015 or
 * later, its argv and command line, the onexit tables, the secure string
 * functions it imports and __stdio_common_vswprintf over the shared printf
 * engine. Only ucrtbase.dll links this file (docs/userland/WIN32.md,
 * "The C runtimes").
 */
#include <stdarg.h>
#include <windows.h>

#include "wformat.h"

typedef unsigned int u32;
typedef unsigned int size_t;
typedef int errno_t;
typedef void(__cdecl *_PVFV)(void);
typedef int(__cdecl *_PIFV)(void);
typedef void(WINAPI *tls_callback)(void *, DWORD, void *);
typedef struct {
    int newmode;
} _startupinfo;

#define EINVAL 22
#define ERANGE 34
#define STRUNCATE 80
#define TRUNCATE ((size_t)-1)
/* What __fastfail leaves as the exit status. */
#define STATUS_STACK_BUFFER_OVERRUN 0xc0000409u

/* From msvcrt.c, memory.c and wstring.c. */
void __cdecl __set_app_type(int type);
int __cdecl __getmainargs(int *argc, char ***argv, char ***envp, int expand_wildcards, _startupinfo *startup);
int __cdecl __wgetmainargs(int *argc, WCHAR ***argv, WCHAR ***envp, int expand_wildcards, _startupinfo *startup);
_PVFV __cdecl _onexit(_PVFV function);
unsigned int __cdecl _controlfp(unsigned int new_value, unsigned int mask);
void sxw_crt_set_thread_local_exit(tls_callback callback);
void *__cdecl malloc(size_t size);
void *__cdecl realloc(void *block, size_t size);
void __cdecl free(void *block);
__declspec(noreturn) void __cdecl abort(void);
__declspec(noreturn) void __cdecl exit(int status);
extern char *_acmdln;
extern WCHAR *_wcmdln;
__declspec(dllimport) __declspec(noreturn) void WINAPI ExitProcess(UINT status);

/* ---- Invalid parameters ------------------------------------------------------- */
/*
 * With no handler set, the UCRT ends the process at once through
 * __fastfail, whose status is STATUS_STACK_BUFFER_OVERRUN. No handler can
 * be set here yet: nothing imports _set_invalid_parameter_handler.
 */

static __declspec(noreturn) void invalid_parameter(void) {
    ExitProcess(STATUS_STACK_BUFFER_OVERRUN);
}

__declspec(noreturn) void __cdecl _invalid_parameter_noinfo_noreturn(void) {
    invalid_parameter();
}

void __cdecl _invalid_parameter_noinfo(void) {
    invalid_parameter();
}

/* std::terminate(), with no handler set: abort. */
__declspec(noreturn) void __cdecl terminate(void) {
    abort();
}

/* ---- Start-up ------------------------------------------------------------------ */

void __cdecl _set_app_type(int type) {
    __set_app_type(type);
}

/* _crt_argv_no_arguments, _crt_argv_unexpanded_arguments,
 * _crt_argv_expanded_arguments. Wildcards are not expanded, as
 * __getmainargs does not. */
static int valid_argv_mode(int mode) {
    return mode >= 0 && mode <= 2;
}

errno_t __cdecl _configure_narrow_argv(int mode) {
    if (!valid_argv_mode(mode)) {
        invalid_parameter();
    }
    if (mode == 0) {
        return 0;
    }
    int argc;
    char **argv;
    char **envp;
    _startupinfo startup = {0};
    return __getmainargs(&argc, &argv, &envp, mode == 2, &startup) == 0 ? 0 : 12; /* ENOMEM */
}

errno_t __cdecl _configure_wide_argv(int mode) {
    if (!valid_argv_mode(mode)) {
        invalid_parameter();
    }
    if (mode == 0) {
        return 0;
    }
    int argc;
    WCHAR **argv;
    WCHAR **envp;
    _startupinfo startup = {0};
    return __wgetmainargs(&argc, &argv, &envp, mode == 2, &startup) == 0 ? 0 : 12;
}

/* There is no environment yet (msvcrt.c's __getmainargs). */
int __cdecl _initialize_narrow_environment(void) {
    return 0;
}

int __cdecl _initialize_wide_environment(void) {
    return 0;
}

/* The command line past the program's name and the blanks after it: the
 * name ends at the first blank outside quotes. */
char *__cdecl _get_narrow_winmain_command_line(void) {
    char *s = _acmdln != 0 ? _acmdln : "";
    int quoted = 0;
    while ((unsigned char)*s > ' ' || (*s != 0 && quoted)) {
        if (*s == '"') {
            quoted = !quoted;
        }
        ++s;
    }
    while (*s != 0 && (unsigned char)*s <= ' ') {
        ++s;
    }
    return s;
}

WCHAR *__cdecl _get_wide_winmain_command_line(void) {
    static WCHAR empty[1] = {0};
    WCHAR *s = _wcmdln != 0 ? _wcmdln : empty;
    int quoted = 0;
    while (*s > ' ' || (*s != 0 && quoted)) {
        if (*s == '"') {
            quoted = !quoted;
        }
        ++s;
    }
    while (*s != 0 && *s <= ' ') {
        ++s;
    }
    return s;
}

/* Initializers that may fail: the first nonzero result stops the run and is
 * returned. */
int __cdecl _initterm_e(_PIFV *begin, _PIFV *end) {
    for (_PIFV *p = begin; p < end; ++p) {
        if (*p != 0) {
            int result = (*p)();
            if (result != 0) {
                return result;
            }
        }
    }
    return 0;
}

/* ---- Exit ----------------------------------------------------------------------- */

typedef struct onexit_table {
    _PVFV *first;
    _PVFV *last;
    _PVFV *end;
} onexit_table;

int __cdecl _initialize_onexit_table(onexit_table *table) {
    if (table == 0) {
        return -1;
    }
    if (table->first == table->end) {
        table->first = table->last = table->end = 0;
    }
    return 0;
}

int __cdecl _register_onexit_function(onexit_table *table, _PVFV function) {
    if (table == 0) {
        return -1;
    }
    if (table->last == table->end) {
        u32 count = table->first != 0 ? (u32)(table->end - table->first) : 0u;
        u32 grown = count != 0u ? count * 2u : 32u;
        _PVFV *first = realloc(table->first, grown * sizeof(_PVFV));
        if (first == 0) {
            return -1;
        }
        table->last = first + (table->first != 0 ? table->last - table->first : 0);
        table->first = first;
        table->end = first + grown;
    }
    *table->last++ = function;
    return 0;
}

/* Runs the table's functions newest first and empties it. */
int __cdecl _execute_onexit_table(onexit_table *table) {
    if (table == 0) {
        return -1;
    }
    _PVFV *first = table->first;
    _PVFV *last = table->last;
    table->first = table->last = table->end = 0;
    while (last != 0 && last > first) {
        _PVFV function = *--last;
        if (function != 0) {
            function();
        }
    }
    free(first);
    return 0;
}

/* atexit for a program over ucrtbase: the process's table, which exit and
 * _cexit run (msvcrt.c's). */
int __cdecl _crt_atexit(_PVFV function) {
    return _onexit(function) != 0 ? 0 : -1;
}

/* The callback that destroys the main thread's thread_local objects, run
 * by exit before the atexit functions. A second registration is a bug in
 * the program, which the UCRT ends. */
void __cdecl _register_thread_local_exe_atexit_callback(tls_callback callback) {
    static int registered;
    if (registered) {
        abort();
    }
    registered = 1;
    sxw_crt_set_thread_local_exit(callback);
}

/* The filter around a program's main: the UCRT hands an exception to a
 * signal handler the program set, and none can be set here, so every
 * exception goes on to the next frame. */
int __cdecl _seh_filter_exe(DWORD code, EXCEPTION_POINTERS *pointers) {
    (void)code;
    (void)pointers;
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- Floating point, locale, files ------------------------------------------------ */

#define MCW_EM 0x0008001fu
#define MCW_IC 0x00040000u
#define MCW_RC 0x00000300u
#define MCW_PC 0x00030000u

errno_t __cdecl _controlfp_s(unsigned int *current, unsigned int new_value, unsigned int mask) {
    const unsigned int valid = MCW_EM | MCW_IC | MCW_RC | MCW_PC;
    if ((new_value & mask & ~valid) != 0u) {
        if (current != 0) {
            *current = _controlfp(0, 0);
        }
        invalid_parameter();
    }
    unsigned int value = _controlfp(new_value, mask & valid);
    if (current != 0) {
        *current = value;
    }
    return 0;
}

/* _ENABLE_PER_THREAD_LOCALE 1, _DISABLE_PER_THREAD_LOCALE 2. Only the C
 * locale exists, so the setting changes nothing but its own answer. */
int __cdecl _configthreadlocale(int type) {
    static int per_thread;
    const int previous = per_thread ? 1 : 2;
    if (type == 1) {
        per_thread = 1;
    } else if (type == 2) {
        per_thread = 0;
    } else if (type != 0 && type != -1) {
        invalid_parameter();
    }
    return previous;
}

/* _O_TEXT, _O_BINARY, _O_WTEXT, _O_U16TEXT, _O_U8TEXT. */
errno_t __cdecl _set_fmode(int mode) {
    extern int *__cdecl __p__fmode(void);
    if (mode != 0x4000 && mode != 0x8000 && mode != 0x10000 && mode != 0x20000 && mode != 0x40000) {
        invalid_parameter();
    }
    *__p__fmode() = mode;
    return 0;
}

/* ---- The heap ---------------------------------------------------------------------- */

static int g_new_mode;

/* Whether malloc calls the new handler on failure; returns the old mode. */
int __cdecl _set_new_mode(int mode) {
    if (mode != 0 && mode != 1) {
        invalid_parameter();
    }
    const int previous = g_new_mode;
    g_new_mode = mode;
    return previous;
}

/* Calls the new handler; none can be set here, so the allocation fails. */
int __cdecl _callnewh(size_t size) {
    (void)size;
    return 0;
}

/* ---- Strings ------------------------------------------------------------------------ */

int __cdecl tolower(int c) {
    return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

/* The secure functions: an invalid argument or a destination too small is
 * an invalid parameter, after the destination is emptied; with count
 * _TRUNCATE what fits is kept and STRUNCATE returned. */

errno_t __cdecl _wcslwr_s(WCHAR *s, size_t size) {
    if (s == 0 || size == 0u) {
        invalid_parameter();
    }
    size_t n = 0;
    while (n < size && s[n] != 0) {
        ++n;
    }
    if (n == size) {
        s[0] = 0;
        invalid_parameter();
    }
    for (size_t i = 0; i < n; ++i) {
        if (s[i] >= 'A' && s[i] <= 'Z') {
            s[i] = (WCHAR)(s[i] - 'A' + 'a');
        }
    }
    return 0;
}

errno_t __cdecl wcscpy_s(WCHAR *destination, size_t size, const WCHAR *source) {
    if (destination == 0 || size == 0u) {
        invalid_parameter();
    }
    if (source == 0) {
        destination[0] = 0;
        invalid_parameter();
    }
    for (size_t i = 0; i < size; ++i) {
        destination[i] = source[i];
        if (source[i] == 0) {
            return 0;
        }
    }
    destination[0] = 0;
    invalid_parameter();
}

/* Copies at most count units of source into destination at `at`, with a
 * terminator; the shared tail of wcsncpy_s and wcsncat_s. */
static errno_t copy_counted(WCHAR *destination, size_t size, size_t at, const WCHAR *source, size_t count) {
    size_t i = 0;
    while (at + i < size && i != count && source[i] != 0) {
        destination[at + i] = source[i];
        ++i;
    }
    if (at + i < size) {
        destination[at + i] = 0;
        return 0;
    }
    if (count == TRUNCATE) {
        destination[size - 1u] = 0;
        return STRUNCATE;
    }
    destination[0] = 0;
    invalid_parameter();
}

errno_t __cdecl wcsncpy_s(WCHAR *destination, size_t size, const WCHAR *source, size_t count) {
    if (count == 0u && destination == 0 && size == 0u) {
        return 0;
    }
    if (destination == 0 || size == 0u) {
        invalid_parameter();
    }
    if (count == 0u) {
        destination[0] = 0;
        return 0;
    }
    if (source == 0) {
        destination[0] = 0;
        invalid_parameter();
    }
    return copy_counted(destination, size, 0, source, count);
}

errno_t __cdecl wcsncat_s(WCHAR *destination, size_t size, const WCHAR *source, size_t count) {
    if (count == 0u && destination == 0 && size == 0u) {
        return 0;
    }
    if (destination == 0 || size == 0u) {
        invalid_parameter();
    }
    if (source == 0 && count != 0u) {
        destination[0] = 0;
        invalid_parameter();
    }
    size_t at = 0;
    while (at < size && destination[at] != 0) {
        ++at;
    }
    if (at == size) {
        destination[0] = 0;
        invalid_parameter();
    }
    if (count == 0u) {
        return 0;
    }
    return copy_counted(destination, size, at, source, count);
}

static int in_set(WCHAR c, const WCHAR *set) {
    for (; *set != 0; ++set) {
        if (*set == c) {
            return 1;
        }
    }
    return 0;
}

/* strtok with the position kept by the caller. */
WCHAR *__cdecl wcstok_s(WCHAR *s, const WCHAR *delimiters, WCHAR **context) {
    if (context == 0 || delimiters == 0 || (s == 0 && *context == 0)) {
        invalid_parameter();
    }
    WCHAR *p = s != 0 ? s : *context;
    while (*p != 0 && in_set(*p, delimiters)) {
        ++p;
    }
    if (*p == 0) {
        *context = p;
        return 0;
    }
    WCHAR *token = p;
    while (*p != 0 && !in_set(*p, delimiters)) {
        ++p;
    }
    if (*p != 0) {
        *p++ = 0;
    }
    *context = p;
    return token;
}

/* ---- stdio ------------------------------------------------------------------------- */

/* The options word of __stdio_common_*, from corecrt_stdio_config.h. */
#define PRINTF_LEGACY_VSPRINTF_NULL_TERMINATION 1ull
#define PRINTF_STANDARD_SNPRINTF_BEHAVIOR 2ull
#define PRINTF_LEGACY_WIDE_SPECIFIERS 4ull
#define PRINTF_LEGACY_MSVCRT_COMPATIBILITY 8ull
#define PRINTF_LEGACY_THREE_DIGIT_EXPONENTS 16ull
#define PRINTF_STANDARD_ROUNDING 32ull

static u32 engine_options(unsigned long long options) {
    u32 flags = SXW_FORMAT_FLOATS | SXW_FORMAT_UCRT;
    if ((options & PRINTF_LEGACY_WIDE_SPECIFIERS) != 0u) {
        flags |= SXW_FORMAT_LEGACY_WIDE;
    }
    if ((options & PRINTF_LEGACY_MSVCRT_COMPATIBILITY) != 0u) {
        flags |= SXW_FORMAT_MSVCRT_SPECIALS;
    }
    if ((options & PRINTF_LEGACY_THREE_DIGIT_EXPONENTS) != 0u) {
        flags |= SXW_FORMAT_THREE_DIGIT_EXPONENTS;
    }
    if ((options & PRINTF_STANDARD_ROUNDING) != 0u) {
        flags |= SXW_FORMAT_ROUND_EVEN;
    }
    return flags;
}

/* Every wide sprintf of a UCRT program. With no buffer it only counts. When
 * the result does not fit: with the legacy vsprintf option -1 and no
 * terminator past count; otherwise the last unit becomes the terminator and
 * the answer is the full length (standard snprintf) or -2. The locale is
 * ignored: there is only the C locale. */
int __cdecl __stdio_common_vswprintf(unsigned long long options, WCHAR *buffer, size_t count,
                                     const WCHAR *format, void *locale, va_list args) {
    (void)locale;
    if (format == 0 || (buffer == 0 && count != 0u)) {
        invalid_parameter();
    }
    u32 length = sxw_wformat(buffer, buffer != 0 ? count : 0u, format, args, engine_options(options));
    if (buffer == 0) {
        return (int)length;
    }
    if (length < count) {
        buffer[length] = 0;
        return (int)length;
    }
    if ((options & PRINTF_LEGACY_VSPRINTF_NULL_TERMINATION) != 0u) {
        return length == count ? (int)length : -1;
    }
    if (count != 0u) {
        buffer[count - 1u] = 0;
    }
    if ((options & PRINTF_STANDARD_SNPRINTF_BEHAVIOR) != 0u) {
        return (int)length;
    }
    return count != 0u ? -2 : -1;
}

/* swprintf_s: a result that does not fit is an invalid parameter. */
int __cdecl __stdio_common_vswprintf_s(unsigned long long options, WCHAR *buffer, size_t count,
                                       const WCHAR *format, void *locale, va_list args) {
    (void)locale;
    if (format == 0 || buffer == 0 || count == 0u) {
        invalid_parameter();
    }
    u32 length = sxw_wformat(buffer, count, format, args, engine_options(options));
    if (length >= count) {
        buffer[0] = 0;
        invalid_parameter();
    }
    buffer[length] = 0;
    return (int)length;
}
