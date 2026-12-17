/*
 * wformat.h -- The wide printf engine of msvcrt's _vsnwprintf family and
 * user32's wvsprintfW. Compiled into each DLL that formats; not exported.
 */
#ifndef SXW_DLLS_WFORMAT_H
#define SXW_DLLS_WFORMAT_H

#include <stdarg.h>

/* Floating point conversions (%e, %f, %g): msvcrt's, not wsprintf's. */
#define SXW_FORMAT_FLOATS 1u
/* The Universal CRT's conversions (ucrtbase's __stdio_common_vswprintf):
 * "ll" and "j" are 64 bits, "hh" a char, "z" and "t" 32 bits; %F; a float's
 * digits exact to the last one asked for, infinity as "inf", and an
 * exponent of at least two digits. Each of the flags below brings one
 * msvcrt.dll behaviour back, as the UCRT's legacy options do. */
#define SXW_FORMAT_UCRT 2u
/* %s and %c are wide, %S and %C narrow (msvcrt.dll's); without it, in
 * UCRT mode, the ISO meaning: %s and %c narrow, %S and %C wide. */
#define SXW_FORMAT_LEGACY_WIDE 4u
/* Exponents of at least three digits. */
#define SXW_FORMAT_THREE_DIGIT_EXPONENTS 8u
/* Infinity and NaN as msvcrt.dll writes them ("1.#INF00"). */
#define SXW_FORMAT_MSVCRT_SPECIALS 16u
/* A tie rounds to even, not up. */
#define SXW_FORMAT_ROUND_EVEN 32u

/* Formats into out[capacity] without a terminator and returns the length of
 * the whole result, which may be more than capacity (the rest is dropped).
 * The conversions are msvcrt's wide ones: %s and %ls a wide string, %S and
 * %hs a narrow one (Windows-1252), %c and %C likewise for a character, d i u
 * o x X p, the flags - + space # 0, width and precision with *, and the
 * lengths h, l, I64 and L; "ll" is l, as in msvcrt.dll of Windows XP. %n is
 * refused (writes nothing). */
unsigned int sxw_wformat(unsigned short *out, unsigned int capacity, const unsigned short *format,
                         va_list args, unsigned int flags);

#endif
