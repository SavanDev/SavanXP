/*
 * The <string.h> libsxfs3 includes, for the freestanding kernel build only.
 *
 * The mem* functions already exist in the kernel with C linkage
 * (arch/x86_64/memory.cpp, kernel/runtime.cpp); strlen is here, inline,
 * since the kernel's own string functions have C++ linkage.
 */
#ifndef SAVANXP_SXFS3_STRING_H
#define SAVANXP_SXFS3_STRING_H

#include <stddef.h>

void* memcpy(void* destination, const void* source, size_t count);
void* memset(void* destination, int value, size_t count);
int memcmp(const void* left, const void* right, size_t count);
void* memmove(void* destination, const void* source, size_t count);

static inline size_t strlen(const char* text) {
    size_t length = 0;
    while (text[length] != 0) {
        ++length;
    }
    return length;
}

#endif
