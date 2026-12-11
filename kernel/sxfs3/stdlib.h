/*
 * The <stdlib.h> libsxfs3 includes, for the freestanding kernel build only.
 *
 * libsxfs3/sxfs3.c allocates with malloc and sorts once with qsort. In the
 * kernel those names map to functions with a prefix of their own, defined
 * with C linkage in kernel/sxfs3.cpp over heap::, so no other C code
 * linked into the kernel picks up a malloc it did not ask for.
 */
#ifndef SAVANXP_SXFS3_STDLIB_H
#define SAVANXP_SXFS3_STDLIB_H

#include <stddef.h>

void* sxfs3_kernel_malloc(size_t size);
void* sxfs3_kernel_calloc(size_t count, size_t size);
void* sxfs3_kernel_realloc(void* memory, size_t size);
void sxfs3_kernel_free(void* memory);
void sxfs3_kernel_qsort(void* base, size_t count, size_t size, int (*compare)(const void*, const void*));

#define malloc(size) sxfs3_kernel_malloc(size)
#define calloc(count, size) sxfs3_kernel_calloc(count, size)
#define realloc(memory, size) sxfs3_kernel_realloc(memory, size)
#define free(memory) sxfs3_kernel_free(memory)
#define qsort(base, count, size, compare) sxfs3_kernel_qsort(base, count, size, compare)

#endif
