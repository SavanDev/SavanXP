/*
 * ucrt.exe -- The WF1 fixture (WIN32_WINFILE_ROADMAP.md). It starts the way
 * a program built with Visual Studio 2015 or later does, its start-up
 * written out: the Universal CRT through the api-ms-win-crt-* names, the
 * Visual C++ runtime and the C++ library, as winfile.exe imports them. Then
 * it checks what winfile reaches: argv and the command line, the onexit
 * tables, the heap, the secure wide strings, the wide sprintf with its
 * options word, a structured exception scope compiled as Visual C++ 2005
 * and later compile one (SEH4, through _except_handler4_common), C++
 * exceptions caught by type, std::_Xlength_error and std::_Xout_of_range,
 * and the order of exit. Everything it writes is the same on Windows 10; it
 * prints no address, handle, path or time.
 *
 * Run it as: ucrt.exe alpha "two words" 3
 */
#include <stdarg.h>

extern "C" {
#include <windows.h>
}

typedef unsigned int size_t_;
typedef void(__cdecl *_PVFV)(void);
typedef int(__cdecl *_PIFV)(void);
typedef void(WINAPI *tls_callback)(void *, DWORD, void *);
struct onexit_table {
    _PVFV *first;
    _PVFV *last;
    _PVFV *end;
};
struct __std_exception_data {
    const char *_What;
    bool _DoFree;
};

extern "C" {
/* api-ms-win-crt-runtime */
__declspec(dllimport) void __cdecl _set_app_type(int type);
__declspec(dllimport) int __cdecl _configure_narrow_argv(int mode);
__declspec(dllimport) int __cdecl _configure_wide_argv(int mode);
__declspec(dllimport) int __cdecl _initialize_narrow_environment(void);
__declspec(dllimport) char *__cdecl _get_narrow_winmain_command_line(void);
__declspec(dllimport) wchar_t *__cdecl _get_wide_winmain_command_line(void);
__declspec(dllimport) int *__cdecl __p___argc(void);
__declspec(dllimport) char ***__cdecl __p___argv(void);
__declspec(dllimport) wchar_t ***__cdecl __p___wargv(void);
__declspec(dllimport) void __cdecl _initterm(_PVFV *begin, _PVFV *end);
__declspec(dllimport) int __cdecl _initterm_e(_PIFV *begin, _PIFV *end);
__declspec(dllimport) int __cdecl _initialize_onexit_table(onexit_table *table);
__declspec(dllimport) int __cdecl _register_onexit_function(onexit_table *table, _PVFV function);
__declspec(dllimport) int __cdecl _execute_onexit_table(onexit_table *table);
__declspec(dllimport) int __cdecl _crt_atexit(_PVFV function);
__declspec(dllimport) void __cdecl _register_thread_local_exe_atexit_callback(tls_callback callback);
__declspec(dllimport) int __cdecl _seh_filter_exe(DWORD code, EXCEPTION_POINTERS *pointers);
__declspec(dllimport) int __cdecl _controlfp_s(unsigned int *current, unsigned int value, unsigned int mask);
__declspec(dllimport) __declspec(noreturn) void __cdecl exit(int status);
__declspec(dllimport) __declspec(noreturn) void __cdecl _invalid_parameter_noinfo_noreturn(void);
__declspec(dllimport) __declspec(noreturn) void __cdecl terminate(void);
/* api-ms-win-crt-heap */
__declspec(dllimport) void *__cdecl malloc(size_t_ size);
__declspec(dllimport) void *__cdecl calloc(size_t_ count, size_t_ size);
__declspec(dllimport) void __cdecl free(void *block);
__declspec(dllimport) int __cdecl _callnewh(size_t_ size);
__declspec(dllimport) int __cdecl _set_new_mode(int mode);
/* api-ms-win-crt-string */
__declspec(dllimport) int __cdecl _wcsicmp(const wchar_t *a, const wchar_t *b);
__declspec(dllimport) int __cdecl _wcslwr_s(wchar_t *s, size_t_ size);
__declspec(dllimport) int __cdecl strcmp(const char *a, const char *b);
__declspec(dllimport) int __cdecl tolower(int c);
__declspec(dllimport) int __cdecl wcscpy_s(wchar_t *d, size_t_ size, const wchar_t *s);
__declspec(dllimport) int __cdecl wcsncat_s(wchar_t *d, size_t_ size, const wchar_t *s, size_t_ count);
__declspec(dllimport) int __cdecl wcsncmp(const wchar_t *a, const wchar_t *b, size_t_ count);
__declspec(dllimport) int __cdecl wcsncpy_s(wchar_t *d, size_t_ size, const wchar_t *s, size_t_ count);
__declspec(dllimport) wchar_t *__cdecl wcstok_s(wchar_t *s, const wchar_t *delimiters, wchar_t **context);
/* api-ms-win-crt-stdio */
__declspec(dllimport) int __cdecl __stdio_common_vswprintf(unsigned long long options, wchar_t *buffer,
                                                            size_t_ count, const wchar_t *format, void *locale,
                                                            va_list args);
__declspec(dllimport) int __cdecl __stdio_common_vswprintf_s(unsigned long long options, wchar_t *buffer,
                                                              size_t_ count, const wchar_t *format, void *locale,
                                                              va_list args);
__declspec(dllimport) int *__cdecl __p__commode(void);
__declspec(dllimport) int __cdecl _set_fmode(int mode);
/* api-ms-win-crt-locale, api-ms-win-crt-math */
__declspec(dllimport) int __cdecl _configthreadlocale(int type);
__declspec(dllimport) void __cdecl __setusermatherr(int(__cdecl *handler)(void *));
/* vcruntime140 */
__declspec(dllimport) EXCEPTION_DISPOSITION __cdecl _except_handler4_common(
    ULONG_PTR *cookie, void(__fastcall *check)(ULONG_PTR), void *record, void *frame, void *context,
    void *dispatcher);
__declspec(dllimport) void **__cdecl __current_exception(void);
__declspec(dllimport) void **__cdecl __current_exception_context(void);
__declspec(dllimport) void __cdecl __std_exception_copy(const __std_exception_data *from, __std_exception_data *to);
__declspec(dllimport) void __cdecl __std_exception_destroy(__std_exception_data *data);
}

/* What Visual C++'s static start-up code defines when an image uses
 * floating point. */
extern "C" int _fltused = 0x9875;

/* Imported, as winfile imports them, and never called. */
void *volatile g_never_called[2] = {(void *)_invalid_parameter_noinfo_noreturn, (void *)terminate};

/* type_info's vftable: this image's type descriptors point at it. */
__asm__(".section .rdata,\"dr\"\n"
        ".globl \"??_7type_info@@6B@\"\n"
        "\"??_7type_info@@6B@\":\n\t"
        ".long 0\n"
        ".text");

void __cdecl operator delete(void *block) noexcept {
    free(block);
}

void __cdecl operator delete(void *block, unsigned int) noexcept {
    free(block);
}

/* ---- Output ------------------------------------------------------------------ */

static void write_bytes(const char *text, DWORD length) {
    DWORD written;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, length, &written, 0) || written != length) {
        ExitProcess(1);
    }
}

static void say(const char *text) {
    DWORD n = 0;
    while (text[n] != 0) {
        ++n;
    }
    write_bytes(text, n);
}

/* A wide text as bytes: every unit the fixture prints is ASCII; anything
 * else shows as '?'. With n -1, up to the terminator. */
static void say_wide(const wchar_t *text, int n) {
    for (int i = 0; n < 0 ? text[i] != 0 : i < n; ++i) {
        char c = text[i] < 0x80 ? (char)text[i] : '?';
        write_bytes(&c, 1);
    }
}

static void say_dec(int value) {
    char digits[12];
    int n = 11;
    unsigned magnitude = value < 0 ? 0u - (unsigned)value : (unsigned)value;
    digits[n] = 0;
    do {
        digits[--n] = (char)('0' + magnitude % 10u);
        magnitude /= 10u;
    } while (magnitude != 0u);
    if (value < 0) {
        digits[--n] = '-';
    }
    say(digits + n);
}

static void say_hex(unsigned value) {
    char digits[11] = "0x";
    for (int i = 0; i < 8; ++i) {
        digits[2 + i] = "0123456789abcdef"[(value >> (28 - 4 * i)) & 15u];
    }
    digits[10] = 0;
    say(digits);
}

/* ---- Start-up ------------------------------------------------------------------ */

static int g_initialized;

static void __cdecl init_one(void) {
    g_initialized = g_initialized * 10 + 1;
}

static void __cdecl init_two(void) {
    g_initialized = g_initialized * 10 + 2;
}

static int __cdecl init_ok(void) {
    g_initialized = g_initialized * 10 + 3;
    return 0;
}

static int __cdecl init_fails(void) {
    g_initialized = g_initialized * 10 + 4;
    return 5;
}

static int __cdecl init_never(void) {
    g_initialized = g_initialized * 10 + 9;
    return 0;
}

static int __cdecl matherr(void *exception) {
    (void)exception;
    return 0;
}

static void startup(void) {
    _set_app_type(1); /* _crt_console_app */
    __setusermatherr(matherr);
    say("startup: set_fmode ");
    say_dec(_set_fmode(0x4000));
    say(", commode ");
    say_dec(*__p__commode());
    say("\r\n");

    say("startup: configthreadlocale query ");
    say_dec(_configthreadlocale(0));
    say(", enable ");
    say_dec(_configthreadlocale(1));
    say(", query ");
    say_dec(_configthreadlocale(0));
    say(", disable ");
    say_dec(_configthreadlocale(2));
    say("\r\n");

    unsigned int cw = 0;
    say("startup: controlfp_s ");
    say_dec(_controlfp_s(&cw, 0, 0));
    say(", control word ");
    say_hex(cw);
    _controlfp_s(&cw, 0x00020000u, 0x00030000u);
    say(", _PC_24 ");
    say_hex(cw);
    _controlfp_s(&cw, 0x00010000u, 0x00030000u);
    say(", _PC_53 ");
    say_hex(cw);
    say("\r\n");

    static _PVFV c_init[] = {init_one, 0, init_two};
    static _PIFV e_init[] = {init_ok, init_fails, init_never};
    _initterm(c_init, c_init + 3);
    const int failed = _initterm_e(e_init, e_init + 3);
    say("startup: initterm ");
    say_dec(g_initialized);
    say(", initterm_e result ");
    say_dec(failed);
    say("\r\n");
}

static void arguments(void) {
    say("argv: configure narrow ");
    say_dec(_configure_narrow_argv(1));
    say(", environment ");
    say_dec(_initialize_narrow_environment());
    say(", argc ");
    const int argc = *__p___argc();
    say_dec(argc);
    char **argv = *__p___argv();
    for (int i = 1; i < argc; ++i) {
        say(", [");
        say(argv[i]);
        say("]");
    }
    say("\r\n");
    say("argv: configure wide ");
    say_dec(_configure_wide_argv(1));
    wchar_t **wargv = *__p___wargv();
    for (int i = 1; i < *__p___argc(); ++i) {
        say(", [");
        say_wide(wargv[i], -1);
        say("]");
    }
    say("\r\n");
    say("argv: narrow tail [");
    say(_get_narrow_winmain_command_line());
    say("], wide tail [");
    say_wide(_get_wide_winmain_command_line(), -1);
    say("]\r\n");
}

/* ---- The heap and strings --------------------------------------------------------- */

static void heap(void) {
    unsigned char *block = (unsigned char *)malloc(16);
    unsigned *zeros = (unsigned *)calloc(4, sizeof(unsigned));
    int zeroed = zeros != 0 && zeros[0] == 0 && zeros[1] == 0 && zeros[2] == 0 && zeros[3] == 0;
    say("heap: malloc ");
    say(block != 0 ? "yes" : "no");
    say(", calloc zeroed ");
    say(zeroed ? "yes" : "no");
    free(block);
    free(zeros);
    free(0);
    say(", set_new_mode ");
    say_dec(_set_new_mode(1));
    say(" then ");
    say_dec(_set_new_mode(0));
    say(", callnewh ");
    say_dec(_callnewh(16));
    say("\r\n");
}

static void strings(void) {
    say("strings: wcsicmp ");
    say_dec(_wcsicmp(L"Hello", L"hELLO"));
    say(" ");
    say_dec(_wcsicmp(L"abc", L"ABD") < 0 ? -1 : 1);
    say(", strcmp ");
    say_dec(strcmp("abc", "abd") < 0 ? -1 : 1);
    say(" ");
    say_dec(strcmp("same", "same"));
    say(", tolower ");
    char lowered[4] = {(char)tolower('Q'), (char)tolower('q'), (char)tolower('5'), 0};
    say(lowered);
    say(", wcsncmp ");
    say_dec(wcsncmp(L"prefix-a", L"prefix-b", 7));
    say(" ");
    say_dec(wcsncmp(L"prefix-a", L"prefix-b", 8) < 0 ? -1 : 1);
    say("\r\n");

    wchar_t buffer[12];
    say("strings: wcscpy_s ");
    say_dec(wcscpy_s(buffer, 12, L"MiXeD Case"));
    say(" [");
    say_wide(buffer, -1);
    say("], wcslwr_s ");
    say_dec(_wcslwr_s(buffer, 12));
    say(" [");
    say_wide(buffer, -1);
    say("]\r\n");

    say("strings: wcsncpy_s ");
    say_dec(wcsncpy_s(buffer, 12, L"abcdef", 3));
    say(" [");
    say_wide(buffer, -1);
    say("], wcsncat_s ");
    say_dec(wcsncat_s(buffer, 12, L"XYZ", 2));
    say(" [");
    say_wide(buffer, -1);
    say("], truncated ");
    say_dec(wcsncat_s(buffer, 12, L"0123456789", (size_t_)-1));
    say(" [");
    say_wide(buffer, -1);
    say("], copy truncated ");
    say_dec(wcsncpy_s(buffer, 4, L"longer", (size_t_)-1));
    say(" [");
    say_wide(buffer, -1);
    say("]\r\n");

    wchar_t line[] = L",,one, two,,three ,";
    wchar_t *context = 0;
    say("strings: wcstok_s");
    for (wchar_t *token = wcstok_s(line, L", ", &context); token != 0; token = wcstok_s(0, L", ", &context)) {
        say(" [");
        say_wide(token, -1);
        say("]");
    }
    say("\r\n");
}

/* ---- The wide sprintf ------------------------------------------------------------- */

#define LEGACY_VSPRINTF_NULL_TERMINATION 1ull
#define STANDARD_SNPRINTF_BEHAVIOR 2ull
#define LEGACY_WIDE_SPECIFIERS 4ull
#define LEGACY_MSVCRT_COMPATIBILITY 8ull
#define LEGACY_THREE_DIGIT_EXPONENTS 16ull
#define STANDARD_ROUNDING 32ull

static int format(unsigned long long options, wchar_t *buffer, size_t_ count, const wchar_t *text, ...) {
    va_list args;
    va_start(args, text);
    int result = __stdio_common_vswprintf(options, buffer, count, text, 0, args);
    va_end(args);
    return result;
}

static int format_s(unsigned long long options, wchar_t *buffer, size_t_ count, const wchar_t *text, ...) {
    va_list args;
    va_start(args, text);
    int result = __stdio_common_vswprintf_s(options, buffer, count, text, 0, args);
    va_end(args);
    return result;
}

static wchar_t g_out[160];

static void show(const char *label, int result) {
    say("printf: ");
    say(label);
    say(" ");
    say_dec(result);
    say(" ");
    say_wide(g_out, -1);
    say("\r\n");
}

/* The buffer after a call that may leave it unterminated: every unit of
 * the first n, '#' where nothing was written and '@' for a terminator. */
static void show_units(const char *label, int result, int n) {
    say("printf: ");
    say(label);
    say(" ");
    say_dec(result);
    say(" ");
    for (int i = 0; i < n; ++i) {
        say_wide(g_out[i] == 0 ? L"@" : &g_out[i], 1);
    }
    say("\r\n");
}

static void fill(void) {
    for (unsigned i = 0; i < sizeof(g_out) / sizeof(g_out[0]); ++i) {
        g_out[i] = L'#';
    }
}

static void printing(void) {
    const unsigned long long legacy = LEGACY_WIDE_SPECIFIERS;
    const size_t_ n = sizeof(g_out) / sizeof(g_out[0]);
    show("legacy strings", format(legacy, g_out, n, L"[%s|%S|%c|%C|%ls|%hs|%5s|%-5s|%.2s]", L"wide", "narrow", L'w',
                                  'n', L"l", "h", L"r", L"l", L"cut"));
    show("iso strings", format(0, g_out, n, L"[%s|%S|%c|%C|%ls|%hs]", "narrow", L"wide", 'n', L'w', L"l", "h"));
    show("integers", format(legacy, g_out, n, L"[%d|%5d|%-5d|%05d|%+d|% d|%x|%X|%#x|%o|%#o|%u|%.3d]", -42, 42, 42,
                            42, 42, 42, 255, 255, 255, 8, 8, 4000000000u, 7));
    show("lengths", format(legacy, g_out, n, L"[%lld|%llx|%hhd|%hhu|%hd|%zu|%jd|%td|%I64d|%ld]", -1234567890123ll,
                           0x123456789abcll, 300, 300, 70000, (size_t_)7, -5ll, 9, 9000000000ll, -6l));
    show("pointer", format(legacy, g_out, n, L"[%p]", (void *)0x1234));
    show("floats", format(legacy, g_out, n, L"[%f|%.2f|%e|%E|%g|%G|%.3g|%10.3f|%-10.1e|%#.0f|%+.1f]", 3.14159,
                          2.675, 12345.678, 0.000123, 100000.0, 1e-5, 1234567.0, -1.5, 6.02e23, 3.0, 2.25));
    show("large", format(legacy, g_out, n, L"[%g|%e|%.0f]", 1e100, 1e-100, 1e20));
    show("three digit exponents", format(legacy | LEGACY_THREE_DIGIT_EXPONENTS, g_out, n, L"[%e|%g]", 1.5, 1e-5));
    volatile double big = 1e308;
    const double infinity = big * 10.0;
    show("infinity", format(legacy, g_out, n, L"[%f|%F|%e|%5.1f]", infinity, -infinity, infinity, infinity));
    show("msvcrt infinity", format(legacy | LEGACY_MSVCRT_COMPATIBILITY, g_out, n, L"[%f|%e]", infinity, -infinity));
    show("rounding", format(legacy, g_out, n, L"[%.0f|%.0f|%.0f|%.1f|%.2f]", 0.5, 1.5, 2.5, 0.25, 0.125));
    show("standard rounding",
         format(legacy | STANDARD_ROUNDING, g_out, n, L"[%.0f|%.0f|%.0f|%.1f|%.2f]", 0.5, 1.5, 2.5, 0.25, 0.125));
    show("digits", format(legacy, g_out, n, L"[%.20f|%.17g|%.25e]", 0.1, 0.1, 1.0 / 3.0));

    fill();
    show_units("truncated", format(legacy, g_out, 8, L"%s", L"0123456789"), 9);
    fill();
    show_units("truncated null termination",
               format(legacy | LEGACY_VSPRINTF_NULL_TERMINATION, g_out, 8, L"%s", L"0123456789"), 9);
    fill();
    show_units("exact null termination",
               format(legacy | LEGACY_VSPRINTF_NULL_TERMINATION, g_out, 10, L"%s", L"0123456789"), 11);
    fill();
    show_units("exact", format(legacy, g_out, 10, L"%s", L"0123456789"), 11);
    fill();
    show_units("truncated standard", format(legacy | STANDARD_SNPRINTF_BEHAVIOR, g_out, 8, L"%s", L"0123456789"),
               9);
    fill();
    show_units("count only", format(legacy, 0, 0, L"%s-%d", L"0123456789", 42), 1);
    fill();
    show_units("count zero", format(legacy, g_out, 0, L"%s", L"abc"), 2);
    show("secure", format_s(legacy, g_out, 16, L"%d-%s", 7, L"ok"));
}

/* ---- SEH4: a scope as Visual C++ 2005 and later compile it -------------------------
 *
 * eh4_scope(code) is written out as that compiler writes a function with
 *
 *     __try {                      // level 0
 *         __try {                  // level 1
 *             RaiseException(code, 0, 0, NULL);
 *         } __finally { eh4_finally(); }
 *     } __except (eh4_filter(GetExceptionCode())) { eh4_handler(); return 1; }
 *     return 0;
 *
 * the frame registered with the image's own _except_handler4, which hands
 * its security cookie and check to vcruntime140's _except_handler4_common.
 * The scope table is stored XORed with the cookie, and an EH cookie, EBP
 * XORed with the cookie, sits 40 bytes below EBP.
 */

extern "C" {
ULONG_PTR __security_cookie = 0xbb40e64eu;

void __fastcall __security_check_cookie(ULONG_PTR cookie) {
    if (cookie != __security_cookie) {
        say("eh4: cookie check failed\r\n");
        ExitProcess(30);
    }
}

EXCEPTION_DISPOSITION __cdecl _except_handler4(void *record, void *frame, void *context, void *dispatcher) {
    return _except_handler4_common(&__security_cookie, __security_check_cookie, record, frame, context,
                                   dispatcher);
}

__attribute__((used)) LONG __cdecl eh4_filter(DWORD code) {
    say("eh4: filter ");
    say_hex(code);
    say("\r\n");
    return code == 0xe0000005u ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_EXECUTE_HANDLER;
}

__attribute__((used)) void __cdecl eh4_finally(void) {
    say("eh4: finally\r\n");
}

__attribute__((used)) void __cdecl eh4_handler(void) {
    say("eh4: handler\r\n");
}

__attribute__((used)) void __cdecl eh4_raise(DWORD code) {
    RaiseException(code, 0, 0, 0);
}

int __cdecl eh4_scope(DWORD code);
}

__asm__(".safeseh __except_handler4\n"
        ".section .rdata,\"dr\"\n"
        ".p2align 2\n"
        "_eh4_table:\n\t"
        ".long 0xfffffffe\n\t" /* no GS cookie */
        ".long 0\n\t"
        ".long -40\n\t" /* the EH cookie, XORed with EBP */
        ".long 0\n\t"
        ".long -2, _eh4_filter0, _eh4_handler0\n\t" /* level 0 */
        ".long 0, 0, _eh4_finally1\n" /* level 1, inside 0: a __finally */
        ".text\n"
        ".globl _eh4_scope\n"
        "_eh4_scope:\n\t"
        "pushl %ebp\n\t"
        "movl %esp, %ebp\n\t"
        "pushl $-2\n\t"               /* -4: the try level */
        "pushl $_eh4_table\n\t"       /* -8: the scope table */
        "pushl $__except_handler4\n\t" /* -12 */
        "pushl %fs:0\n\t"             /* -16: the registration */
        "subl $8, %esp\n\t"           /* -20: exception pointers, -24: ESP */
        "pushl %ebx\n\t"
        "pushl %esi\n\t"
        "pushl %edi\n\t"
        "movl ___security_cookie, %eax\n\t"
        "xorl %eax, -8(%ebp)\n\t"
        "xorl %ebp, %eax\n\t"
        "pushl %eax\n\t"              /* -40: the EH cookie */
        "leal -16(%ebp), %eax\n\t"
        "movl %eax, %fs:0\n\t"
        "movl %esp, -24(%ebp)\n\t"
        "movl $0, -4(%ebp)\n\t"
        "movl $1, -4(%ebp)\n\t"
        "pushl 8(%ebp)\n\t"
        "calll _eh4_raise\n\t"
        "addl $4, %esp\n\t"
        "movl $0, -4(%ebp)\n\t"
        "calll _eh4_finally1\n\t"
        "movl $-2, -4(%ebp)\n\t"
        "xorl %eax, %eax\n\t"
        "jmp 1f\n"
        "_eh4_filter0:\n\t"
        "movl -20(%ebp), %eax\n\t"
        "movl (%eax), %eax\n\t"
        "pushl (%eax)\n\t"
        "calll _eh4_filter\n\t"
        "addl $4, %esp\n\t"
        "retl\n"
        "_eh4_handler0:\n\t"
        "movl -24(%ebp), %esp\n\t"
        "calll _eh4_handler\n\t"
        "movl $-2, -4(%ebp)\n\t"
        "movl $1, %eax\n"
        "1:\n\t"
        "movl -16(%ebp), %ecx\n\t"
        "movl %ecx, %fs:0\n\t"
        "movl -28(%ebp), %ebx\n\t"
        "movl -32(%ebp), %esi\n\t"
        "movl -36(%ebp), %edi\n\t"
        "movl %ebp, %esp\n\t"
        "popl %ebp\n\t"
        "retl\n"
        "_eh4_finally1:\n\t"
        "calll _eh4_finally\n\t"
        "retl\n");

static void seh4(void) {
    for (DWORD code = 0xe0000004u; code <= 0xe0000005u; ++code) {
        const int result = eh4_scope(code);
        say("eh4: returned ");
        say_dec(result);
        say("\r\n");
    }
    EXCEPTION_RECORD record = {};
    record.ExceptionCode = 0xe0000001u;
    CONTEXT context = {};
    EXCEPTION_POINTERS pointers = {&record, &context};
    say("eh4: seh_filter_exe ");
    say_dec(_seh_filter_exe(record.ExceptionCode, &pointers));
    say("\r\n");
}

/* ---- C++ exceptions ---------------------------------------------------------------- */

/* The classes as Visual C++'s headers declare them (vcruntime_exception.h,
 * stdexcept), so this image's catches name the types msvcp140 throws. */
namespace std {

class exception {
public:
    exception() noexcept : _Data() {}
    exception(const exception &other) noexcept : _Data() {
        __std_exception_copy(&other._Data, &_Data);
    }
    virtual ~exception() noexcept {
        __std_exception_destroy(&_Data);
    }
    virtual const char *what() const {
        return _Data._What != nullptr ? _Data._What : "Unknown exception";
    }

private:
    __std_exception_data _Data;
};

class logic_error : public exception {};
class length_error : public logic_error {};
class out_of_range : public logic_error {};

[[noreturn]] __declspec(dllimport) void __cdecl _Xlength_error(const char *message);
[[noreturn]] __declspec(dllimport) void __cdecl _Xout_of_range(const char *message);

}  // namespace std

struct Trace {
    const char *text;
    ~Trace() {
        say(text);
    }
};

static __declspec(noinline) void throw_int(void) {
    Trace local = {"c++: thrower's local destroyed\r\n"};
    throw 7;
}

static void cxx(void) {
    try {
        throw_int();
    } catch (long) {
        say("c++: caught as long\r\n");
    } catch (int value) {
        const EXCEPTION_RECORD *record = *(EXCEPTION_RECORD **)__current_exception();
        say("c++: caught int ");
        say_dec(value);
        say(", current exception ");
        say_hex(record != nullptr ? record->ExceptionCode : 0u);
        say(", context ");
        say(*__current_exception_context() != nullptr ? "yes" : "no");
        say("\r\n");
    }
    try {
        std::_Xlength_error("vector too long");
    } catch (std::out_of_range &) {
        say("c++: length error caught as out_of_range\r\n");
    } catch (std::length_error &error) {
        say("c++: length_error [");
        say(error.what());
        say("]\r\n");
    }
    try {
        std::_Xout_of_range("invalid string position");
    } catch (std::out_of_range error) {
        say("c++: out_of_range by value [");
        say(error.what());
        say("]\r\n");
    }
    try {
        std::_Xout_of_range("as its base");
    } catch (std::exception &error) {
        say("c++: std::exception [");
        say(error.what());
        say("]\r\n");
    }

    const char text[] = "owned";
    __std_exception_data owned = {text, true};
    __std_exception_data copy = {};
    __std_exception_copy(&owned, &copy);
    __std_exception_data borrowed = {text, false};
    __std_exception_data alias = {};
    __std_exception_copy(&borrowed, &alias);
    say("c++: exception copy [");
    say(copy._What);
    say("] owned ");
    say(copy._DoFree && copy._What != text ? "yes" : "no");
    say(", borrowed shared ");
    say(!alias._DoFree && alias._What == text ? "yes" : "no");
    __std_exception_destroy(&copy);
    say(", destroyed ");
    say(copy._What == nullptr && !copy._DoFree ? "yes" : "no");
    say("\r\n");
}

/* ---- Exit ---------------------------------------------------------------------------- */

static void __cdecl table_first(void) {
    say("exit: table function 1\r\n");
}

static void __cdecl table_second(void) {
    say("exit: table function 2\r\n");
}

static void __cdecl atexit_first(void) {
    say("exit: atexit 1\r\n");
}

static void __cdecl atexit_second(void) {
    say("exit: atexit 2\r\n");
}

static void WINAPI thread_local_exit(void *module, DWORD reason, void *reserved) {
    say("exit: thread-local callback, module ");
    say(module == nullptr ? "null" : "set");
    say(", reason ");
    say_dec((int)reason);
    say(", reserved ");
    say(reserved == nullptr ? "null" : "set");
    say("\r\n");
}

static void ending(void) {
    onexit_table table = {};
    say("exit: initialize table ");
    say_dec(_initialize_onexit_table(&table));
    say(", register ");
    say_dec(_register_onexit_function(&table, table_first));
    say(" ");
    say_dec(_register_onexit_function(&table, table_second));
    say("\r\n");
    say_dec(_execute_onexit_table(&table));
    say(" from execute\r\n");
    say("exit: crt_atexit ");
    say_dec(_crt_atexit(atexit_first));
    say(" ");
    say_dec(_crt_atexit(atexit_second));
    say("\r\n");
    _register_thread_local_exe_atexit_callback(thread_local_exit);
    exit(9);
}

extern "C" void WINAPI start(void) {
    startup();
    arguments();
    heap();
    strings();
    printing();
    seh4();
    cxx();
    ending();
}
