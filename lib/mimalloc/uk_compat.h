/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 *
 * Force-included (-include) into every libmimalloc C translation unit.
 * Must come before mimalloc headers: it provides the thread-id hook that
 * mimalloc's portable fallback cannot safely use on unikraft (TLS areas
 * are recycled between threads, so the address of a TLS variable is not
 * a stable unique thread id in the kernel). [Ticket 26eb5c4d50]
 */
#ifndef __MIMALLOC_UK_COMPAT_H__
#define __MIMALLOC_UK_COMPAT_H__

/* nolibc's stdint/limits omit the max macros for the pointer-sized
 * types; mimalloc's platform detection needs them. Guarded, so they
 * vanish if a libc ever provides them. [Ticket 26eb5c4d50] */
#define __STDC_WANT_LIB_EXT1__ 0
#include <stdint.h>
#include <limits.h>
#ifndef INTPTR_MAX
#define INTPTR_MIN  (-INT64_MAX - 1)
#define INTPTR_MAX  INT64_MAX
#endif
#ifndef UINTPTR_MAX
#define UINTPTR_MAX UINT64_MAX
#endif
#ifndef PTRDIFF_MAX
#define PTRDIFF_MIN INTPTR_MIN
#define PTRDIFF_MAX INTPTR_MAX
#endif
/* nolibc's SIZE_MAX/SSIZE_MAX expand to undefined constants; fix up on
 * LP64 (x86_64/aarch64 kernels). [Ticket 26eb5c4d50] */
#if defined(__SIZEOF_SIZE_T__) && __SIZEOF_SIZE_T__ == 8
#if !defined(SIZE_MAX) || (SIZE_MAX != UINT64_MAX)
#undef SIZE_MAX
#define SIZE_MAX UINT64_MAX
#endif
#if !defined(SSIZE_MAX) || (SSIZE_MAX != INT64_MAX)
#undef SSIZE_MAX
#define SSIZE_MAX INT64_MAX
#endif
#endif

/* nolibc has no stdint max macros for the least/max width types either */
#ifndef UINTMAX_MAX
#define UINTMAX_MAX __UINTMAX_MAX__
#endif
#ifndef INTMAX_MAX
#define INTMAX_MAX __INTMAX_MAX__
#define INTMAX_MIN (-__INTMAX_MAX__ - 1)
#endif
#ifndef UINT_LEAST64_MAX
#define UINT_LEAST64_MAX UINT64_MAX
#define INT_LEAST64_MAX INT64_MAX
#define INT_LEAST64_MIN (-INT64_MAX - 1)
#define UINT_LEAST32_MAX 0xffffffffU
#endif
#if !defined(__cplusplus) && !defined(__uintmax_t_defined)
#if defined(__clang__) || defined(__GNUC__)
/* GCC/clang stdint would typedef these; nolibc doesn't */
typedef __UINTMAX_TYPE__ uintmax_t;
typedef __INTMAX_TYPE__ intmax_t;
#define __uintmax_t_defined 1
#endif
#endif

/* The unikraft kernel libc (nolibc) has no wchar_t; mimalloc.h only
 * names it in wide-char prototype declarations we never call.
 * [Ticket 26eb5c4d50] */
#include <stddef.h>
#if !defined(__cplusplus)
typedef int wchar_t;
#endif

/* Unique per live thread, multiple of 4 (mimalloc reserves the bottom
 * two bits of mi_threadid_t). Implemented in ukmimalloc.c backed by a
 * monotonic counter vended to each thread's TLS slot.
 */
extern unsigned long uk_mimalloc_thread_id(void);
#define MI_PRIM_THREAD_ID() uk_mimalloc_thread_id()

#endif /* __MIMALLOC_UK_COMPAT_H__ */
