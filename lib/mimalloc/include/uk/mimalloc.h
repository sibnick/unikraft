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

/*
 * Segment-supply observers for the thread-exit heap-growth pre-check
 * [Ticket 26eb5c4d50].
 *
 * seg_* count the chunks the mimalloc prim layer pulls from (or hands
 * back to) the early heap; "big" chunks are full mimalloc segments
 * (>= 4 MiB), the rest are per-thread heap metadata. tid_vended is the
 * number of mimalloc thread ids handed out since boot (monotonic:
 * ids are never recycled), mi_threads is mimalloc's own live-thread
 * count (without a thread-exit hook it never decreases, so it tracks
 * the number of heaps that stay abandoned).
 */
struct uk_mimalloc_stats {
	__u64 seg_alloc_cnt;
	__u64 seg_alloc_big;
	__u64 seg_alloc_pages;
	__u64 seg_free_cnt;
	__u64 seg_free_pages;
	__u64 tid_vended;
	__u64 mi_threads;
};

void uk_mimalloc_stats(struct uk_mimalloc_stats *st);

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
