// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// Only true if both arguments which must be types are equal.
#define is_type(_T_, _V_) _Generic((_V_), _T_: true, default: false)

#if defined(__KERNEL__)
#include <asm/cacheflush.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#define alloca(size) __builtin_alloca(size)

#else
#include <alloca.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#endif

void *memcpy_and_flush(void *dest, const void *src, size_t count);

void *memory_heap_allocation(size_t size) __attribute__((malloc, returns_nonnull));
void *memory_heap_realloc(void *old_ptr, size_t new_size) __attribute__((returns_nonnull));
void memory_heap_free(const void *ptr) __attribute__((nonnull));
size_t memory_get_page_size(void);

/// Buffer to build one trace entry in. Callable from any context, including
/// interrupts: tracepoints use it for entries too big for the stack.
/// Returns NULL if no buffer is available in this context (the entry is
/// dropped). Release it with memory_entry_buffer_put() before returning.
void *memory_entry_buffer_get(size_t size);
void memory_entry_buffer_put(void *buffer) __attribute__((nonnull));

/* allocates space on stack.
 *  ptr must be pointer to pointer, like void**
 */
#define stack_alloc(ptr, size)                                                            \
	do {                                                                                  \
		_Pragma("GCC diagnostic push") _Pragma("GCC diagnostic ignored \"-Wvla\"") *ptr = \
			alloca(size);                                                                 \
		_Pragma("GCC diagnostic pop")                                                     \
	} while (0)

#ifdef __cplusplus
}
#endif
