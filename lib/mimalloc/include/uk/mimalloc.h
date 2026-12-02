/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 */

#ifndef __UK_MIMALLOC_H__
#define __UK_MIMALLOC_H__

#include <uk/alloc.h>
#include <uk/arch/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * mimalloc general heap frontend [Ticket 26eb5c4d50]
 *
 * `back` is the early heap (ukallocbbuddy): it stays responsible for
 * boot, ISR, ukvmem metadata and page-granular (palloc) traffic, and it
 * serves the coarse power-of-two segments mimalloc carves its heaps
 * from. Once created, the frontend can become the default uk_alloc so
 * uk_malloc()/POSIX paths land in mimalloc while uk_palloc() and
 * friends keep forwarding to `back`.
 *
 * ISR policy: ISRs must not enter mimalloc (its per-thread heap model
 * does not survive an interrupt on top of a half-finished heap
 * operation). Interrupt handlers must allocate through the early heap
 * directly, or via uk_mimalloc_isr_malloc()/uk_mimalloc_isr_free(),
 * which defer cross-tier frees to thread context.
 */

struct uk_alloc *uk_mimalloc_create(struct uk_alloc *back);
int uk_mimalloc_switch_default(struct uk_alloc *early);
struct uk_alloc *uk_mimalloc_get(void);
struct uk_alloc *uk_mimalloc_early_heap(void);

void *uk_mimalloc_isr_malloc(__sz size);
void uk_mimalloc_isr_free(void *ptr);

/* Internal seams used by the vendored unikraft prim layer (same
 * library; not part of the public API).
 */
void *_uk_mimalloc_segment_alloc(__sz size, __sz alignment);
void _uk_mimalloc_segment_free(void *ptr, __sz size);

#ifdef __cplusplus
}
#endif

#endif /* __UK_MIMALLOC_H__ */
