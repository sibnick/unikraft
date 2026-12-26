/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <stddef.h>
#include <errno.h>

#include "vmem.h"
#include <uk/thread.h>
#include <string.h>

#include <uk/essentials.h>
#include <uk/arch/limits.h>
#ifdef CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif /* CONFIG_LIBUKPAGING */
#include <uk/alloc.h>
#include <uk/assert.h>
#include <uk/list.h>
#include <uk/config.h>
#include <uk/arch/spinlock.h>
#include <uk/lcpu.h>
#include <uk/print.h>
#if CONFIG_LIBUKLOCKSTAT
#include <uk/lockstat.h>
#endif
#include <uk/crash.h>
#include <uk/sched.h>

/*
 * Pointer to currently active virtual address space.
 * TODO: This should move to a CPU-local variable
 */
static struct uk_vas *vmem_active_vas;

/* Per-VAS critical section protected by one spinlock per address
 * space. IRQs are NOT masked. The cooperative scheduler refuses to
 * switch threads while the lcpu IRQ counter is raised, so an IRQ mask
 * around this section would make it non-sleepable - and it sleeps:
 * guarded sections allocate VMA structs and call uk_vma_ops callbacks
 * that allocate from the heap, and the heap is demand-paged through
 * this same VAS, so such an allocation can fault and re-enter
 * vmem_pagefault() in the same thread, or wait for a page and yield.
 * The mask also buys no re-entry safety: an exception on the owner's
 * own thread re-enters through the recursion token regardless of the
 * mask, and no other thread can run on this CPU while the owner stays
 * in its section without a scheduler switch. Cross-CPU callers are
 * serialized by the spinlock. [Ticket f05cbd814a]
 *
 * The recursion token is the owning thread (uk_thread_current),
 * falling back to the physical lcpu before the scheduler owns a
 * current thread. A per-CPU token is wrong once several threads share
 * a CPU, which dynamic-glibc guests always do: any second thread on
 * the owner's CPU passed the old owner check, nested, and could clear
 * the token while the real holder was still inside its section. The
 * holder may sleep inside a section and the cooperative scheduler can
 * migrate it at wake; a thread token survives both. A contended
 * acquirer in thread context yields first when this CPU holds no IRQ
 * mask of its own, so a holder runnable here or woken by an IPI can
 * progress; a masked or thread-less acquirer spins. lock_nest tracks
 * nesting: only the outermost lock() takes the spinlock, only the
 * outermost unlock() releases it. The guarded sections call only
 * static vmem_vma_* tree helpers, uk_vma_ops callbacks and
 * ukpaging/ukfallocbuddy functions (downward in the lock order);
 * nothing below ukvmem calls back into ukvmem holding a lower-layer
 * lock. [Ticket 0b5fc23821]
 */
static void *vmem_lock_token(void)
{
	struct uk_thread *t = uk_thread_current();

	return t ? (void *)t : (void *)uk_lcpu_get_current();
}

static unsigned long vmem_vas_lock(struct uk_vas *vas)
{
	void *me = vmem_lock_token();
#if CONFIG_LIBUKLOCKSTAT
	/* Only the outermost (non-nested) acquire reaches the trylock
	 * below, so this records outermost VAS acquires only, as the
	 * baseline needs. ls_spins counts failed try-locks: >0 means
	 * another CPU held the vma-tree lock. [Ticket afeafc9837]
	 */
	__u64 ls_t0 = uk_lockstat_tsc();
	int ls_spins = 0;
#endif

	/* lock_owner can only be cleared by this very thread when it
	 * is the owner, so the token check outside the spinlock is
	 * race-free; a match means we are already inside.
	 */
	while (vas->lock_owner != me) {
		if (ukarch_spin_trylock(&vas->lock)) {
			vas->lock_owner = me;
			vas->lock_nest = 1;
#ifdef CONFIG_LIBUKPAGING
			/* [Ticket 8921c68fee] We may have spun or yielded
			 * here while another CPU held the lock across slow
			 * work (demand faults do disk I/O under this lock),
			 * and meanwhile remote CPUs unmapped ranges and
			 * recycled frames. Fence before this section touches
			 * any translation: paths below walk user pointers
			 * through our TLB immediately.
			 */
			uk_paging_tlb_self_fence();
#endif /* CONFIG_LIBUKPAGING */
#if CONFIG_LIBUKLOCKSTAT
			/* This waiter yields and may migrate, so
			 * on a skewed TSC the second read can land
			 * below ls_t0; clamp rather than underflow
			 * the family cycles total. [Ticket e3952f3330]
			 */
			uk_lockstat_add(UK_LS_VMEM_VAS,
					uk_lockstat_delta(ls_t0,
							  uk_lockstat_tsc()),
					ls_spins > 0);
#endif
			return 0;
		}
#if CONFIG_LIBUKLOCKSTAT
		ls_spins = 1;
#endif
		if (uk_thread_current() != NULL && !uk_lcpu_irqs_disabled())
			uk_sched_yield();
	}
	vas->lock_nest++;
	return 0;
}

static void vmem_vas_unlock(struct uk_vas *vas, unsigned long flags)
{
	void *me = vmem_lock_token();

	(void)flags;
	if (unlikely(vas->lock_owner != me || vas->lock_nest == 0)) {
		uk_pr_crit("vmem: unlock mismatch vas=%p owner=%p cur=%p nest=%u\n",
			   vas, vas->lock_owner, me, vas->lock_nest);
		UK_CRASH("vmem: per-VAS lock ownership lost\n");
	}

	if (--vas->lock_nest > 0)
		return;
	vas->lock_owner = NULL;
	ukarch_spin_unlock(&vas->lock);
}

/* Forward declarations */
static void vmem_vma_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len);
static void vmem_vma_unlink_and_free(struct uk_vma *vma);
static int uk_vma_map_locked(struct uk_vas *vas, __vaddr_t *vaddr, __sz len,
			     unsigned long attr, unsigned long flags,
			     const char *name,
			     const struct uk_vma_ops *ops, void *args);
static int uk_vma_unmap_locked(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
			       unsigned long flags);
static int uk_vma_set_attr_locked(struct uk_vas *vas, __vaddr_t vaddr,
				  __sz len, unsigned long attr,
				  unsigned long flags);
static int uk_vma_advise_locked(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
				unsigned long advice, unsigned long flags);
#ifdef CONFIG_LIBUKPAGING
static int vmem_pagefault_locked(struct uk_vas *vas, __vaddr_t vaddr,
				 unsigned int type,
				 struct uk_lcpu_regs *regs);
#endif /* CONFIG_LIBUKPAGING */

struct uk_vas *uk_vas_get_active(void)
{
	return vmem_active_vas;
}

int uk_vas_set_active(struct uk_vas *vas)
{
#ifdef CONFIG_LIBUKPAGING
	int rc;

	rc = uk_paging_pt_set_active(vas->pt);
	if (unlikely(rc))
		return rc;
#endif /* CONFIG_LIBUKPAGING */

	vmem_active_vas = vas;
	return 0;
}

int uk_vas_init(struct uk_vas *vas, struct uk_pagetable *pt __maybe_unused,
		struct uk_alloc *a)
{
	UK_ASSERT(vas);
	UK_ASSERT(pt);
	UK_ASSERT(a);

	ukarch_spin_init(&vas->lock);

	vas->a = a;

#ifdef CONFIG_LIBUKPAGING
	vas->pt = pt;

	vas->vma_base = UK_PAGING_PAGE_ALIGN_UP(CONFIG_LIBUKVMEM_DEFAULT_BASE);
	UK_ASSERT(uk_paging_vaddr_isvalid(vas->vma_base));
#endif /* CONFIG_LIBUKPAGING */

	vas->flags = 0;

	UK_INIT_LIST_HEAD(&vas->vma_list);

	return 0;
}

void uk_vas_destroy(struct uk_vas *vas)
{
	struct uk_vma *vma, *next;
	unsigned long irq_flags;

	irq_flags = vmem_vas_lock(vas);

	uk_list_for_each_entry_safe(vma, next, &vas->vma_list, vma_list) {
		vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
		vmem_vma_unlink_and_free(vma);
	}

	UK_ASSERT(uk_list_empty(&vas->vma_list));

	vmem_vas_unlock(vas, irq_flags);

	if (vmem_active_vas == vas)
		vmem_active_vas = __NULL;
}

static void vmem_vma_destroy(struct uk_vma *vma)
{
	UK_ASSERT(vma);

	if (vma->ops->destroy)
		vma->ops->destroy(vma);

	uk_free(vma->vas->a, vma);
}

static void vmem_vma_unlink_and_free(struct uk_vma *vma)
{
	UK_ASSERT(vma);
	UK_ASSERT(!uk_list_empty(&vma->vma_list));

	uk_list_del(&vma->vma_list);
	vmem_vma_destroy(vma);
}

static struct uk_vma *vmem_vma_find(struct uk_vas *vas, __vaddr_t vaddr,
				    __sz len)
{
	struct uk_vma *vma;
	__vaddr_t vstart = vaddr;
	__vaddr_t vend = vaddr + MAX(len, (__sz)1);

	UK_ASSERT(vas);
	UK_ASSERT(vaddr <= __VADDR_MAX - len);

	uk_list_for_each_entry(vma, &vas->vma_list, vma_list) {
		if ((vend > vma->start) && (vstart < vma->end))
			return vma;
	}

	return __NULL;
}

const struct uk_vma *uk_vma_find(struct uk_vas *vas, __vaddr_t vaddr)
{
	const struct uk_vma *vma;
	unsigned long irq_flags;

	irq_flags = vmem_vas_lock(vas);
	vma = vmem_vma_find(vas, vaddr, 0);
	vmem_vas_unlock(vas, irq_flags);

	return vma;
}

static int vmem_vma_find_range(struct uk_vas *vas, __vaddr_t *vaddr, __sz *len,
			       struct uk_vma **start, struct uk_vma **end,
			       int strict)
{
	struct uk_vma *vma_start, *vma_end, *next;
	__vaddr_t vstart, vend;
	__sz vl;

	UK_ASSERT(vas);
	UK_ASSERT(start);
	UK_ASSERT(end);

	UK_ASSERT(vaddr);
	vstart = *vaddr;

	UK_ASSERT(len);
	vl = *len;

	UK_ASSERT(vstart <= __VADDR_MAX - vl);
	vend = vstart + vl;

	if (!*start) {
		vma_start = vmem_vma_find(vas, vstart, vl);
		if (unlikely(!vma_start))
			return -ENOENT;
	} else {
		vma_start = *start;
	}

	/* Adjust vstart to make sure it is within the VMA. We expect
	 * vstart to be properly aligned by the caller.
	 */
	UK_ASSERT(vstart < vma_start->end);
	if (vstart < vma_start->start) {
		if (strict)
			return -ENOENT;

		vstart = vma_start->start;
	} else if (vstart > vma_start->start) {
		/* A range start inside a VMA that prefers huge pages does not
		 * need to be aligned to the huge page size: vmem_vma_split()
		 * demotes the pieces that cannot keep huge pages, so only 4 KiB
		 * granularity is required here. [Ticket fc70fb9e58]
		 */
		if (!UK_PAGING_PAGE_ALIGNED(vstart))
			return -EINVAL;
	}

	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(vstart));

	/* Find the end VMA */
	vma_end = vma_start;
	if (likely(vl > 0)) {
		while (vma_end->vma_list.next != &vas->vma_list) {
			if (vend > vma_end->start && vend <= vma_end->end)
				break;

			/* In strict mode, we do not allow the specified
			 * address range to contain holes between VMAs
			 */
			next = uk_list_next_entry(vma_end, vma_list);
			if (strict && vma_end->end != next->start)
				return -ENOENT;

			if (vend <= next->start)
				break;

			vma_end = next;
		}

		/* Adjust vend to make sure it is within the VMA. We expect
		 * vend to be properly aligned by the caller (via len).
		 */
		if (vend > vma_end->end) {
			if (strict)
				return -ENOENT;

			vend = vma_end->end;
		} else if (vend < vma_end->end) {
			/* Same as for the range start above: the end of a range
			 * inside a huge-page VMA is only required to be
			 * 4 KiB-granular. [Ticket fc70fb9e58]
			 */
			if (!UK_PAGING_PAGE_ALIGNED(vend))
				return -EINVAL;
		}
	}

	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(vend));

	UK_ASSERT(vend > vstart);
	UK_ASSERT(vstart >= vma_start->start && vstart < vma_start->end);
	UK_ASSERT(vend > vma_end->start && vend <= vma_end->end);
	UK_ASSERT(uk_paging_vaddr_range_isvalid(vstart, vl));

	*vaddr = vstart;
	*len   = vend - vstart;
	*start = vma_start;
	*end   = vma_end;

	return 0;
}

static void vmem_vma_insert(struct uk_vas *vas, struct uk_vma *vma)
{
	struct uk_list_head *prev;
	struct uk_vma *cur;

	UK_ASSERT(vas);
	UK_ASSERT(uk_list_empty(&vma->vma_list));
	UK_ASSERT(!vmem_vma_find(vas, vma->start, vma->end - vma->start));

	prev = &vas->vma_list;
	uk_list_for_each_entry(cur, &vas->vma_list, vma_list) {
		if (vma->start < cur->end) {
			UK_ASSERT(vma->end <= cur->start);

			uk_list_add(&vma->vma_list, prev);
			return;
		}

		prev = &cur->vma_list;
	}

	uk_list_add_tail(&vma->vma_list, &vas->vma_list);
}

static inline int vmem_vma_can_merge(struct uk_vma *vma, struct uk_vma *next)
{
	UK_ASSERT(vma);
	UK_ASSERT(next);
	UK_ASSERT(vma->vas == next->vas);

	return ((vma->end == next->start) &&
		(vma->ops == next->ops) &&
		(vma->attr == next->attr) &&
		(vma->flags == next->flags) &&
		(vma->page_lvl == next->page_lvl) &&
		(vma->name == next->name));
}

static int vmem_vma_do_try_merge_with_next(struct uk_vma *vma)
{
	struct uk_vma *next;
	int rc;

	UK_ASSERT(vma);

	if (vma->vma_list.next == &vma->vas->vma_list)
		return -ENOENT;

	next = uk_list_next_entry(vma, vma_list);

	if (!vmem_vma_can_merge(vma, next))
		return -EPERM;

	rc = VMA_MERGE(vma, next);
	if (unlikely(rc))
		return rc;

	/* Expand the VMA to include the next VMA */
	vma->end = next->end;

	/* Remove and destroy the next VMA. However, we keep the mapping! */
	vmem_vma_unlink_and_free(next);

	return 0;
}

static struct uk_vma *vmem_vma_try_merge_with_next(struct uk_vma *vma)
{
	vmem_vma_do_try_merge_with_next(vma);
	return vma;
}

static struct uk_vma *vmem_vma_try_merge_with_prev(struct uk_vma *vma)
{
	struct uk_vma *prev;

	if (vma->vma_list.prev == &vma->vas->vma_list)
		return vma;

	prev = uk_list_prev_entry(vma, vma_list);
	return (vmem_vma_do_try_merge_with_next(prev) == 0) ? prev : vma;
}

static struct uk_vma *vmem_vma_try_merge(struct uk_vma *vma)
{
	vmem_vma_try_merge_with_next(vma);
	return vmem_vma_try_merge_with_prev(vma);
}

/*
 * Page level that a piece of a split VMA can use.
 *
 * A VMA with a huge-page preference (page_lvl > UK_PAGING_PAGE_LEVEL)
 * may only demand-in or populate at that level if the VMA as a whole is
 * aligned to it: the fault path aligns the faulting address down to the
 * page level and expects the resulting window to be inside the VMA.
 * Splitting such a VMA at a 4 KiB-granular boundary - for example a
 * POSIX munmap() or mprotect() of a single page inside a 2 MiB mapping -
 * therefore leaves the pieces that are no longer aligned to the huge
 * page size without a page-size preference. Those pieces keep the
 * demand-in policy of the configuration, clamped to the VMA by
 * vmem_largest_level(), while the pieces that stay aligned keep using
 * huge pages. ukpaging splits the huge leaf itself on the first 4
 * KiB-granular operation.
 * [Ticket fc70fb9e58]
 */
static inline int vmem_vma_piece_page_lvl(int page_lvl, __vaddr_t start,
					  __vaddr_t end)
{
	if (page_lvl <= UK_PAGING_PAGE_LEVEL)
		return page_lvl;

	if (UK_PAGING_PAGE_Lx_ALIGNED(start, page_lvl) &&
	    UK_PAGING_PAGE_Lx_ALIGNED(end, page_lvl))
		return page_lvl;

	return -1; /* No preference, 4 KiB demand-in */
}

static int vmem_vma_split(struct uk_vma *vma, __vaddr_t vaddr,
			  struct uk_vma **new_vma)
{
	struct uk_vma *v = __NULL;
	int rc;

	UK_ASSERT(vma);
	UK_ASSERT(new_vma);

	UK_ASSERT(vaddr >= vma->start && vaddr < vma->end);
	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(vaddr));
	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(vma->end - vaddr));

	rc = VMA_SPLIT(vma, vaddr, &v);
	if (unlikely(rc))
		return rc;

	if (!v) {
		v = uk_malloc(vma->vas->a, sizeof(struct uk_vma));
		if (unlikely(!v))
			return -ENOMEM;
	}

	UK_ASSERT(v);

	UK_INIT_LIST_HEAD(&v->vma_list);
	v->start	= vaddr;
	v->end		= vma->end;
	v->vas		= vma->vas;
	v->ops		= vma->ops;
	v->attr		= vma->attr;
	v->flags	= vma->flags;
	v->page_lvl	= vmem_vma_piece_page_lvl(vma->page_lvl, vaddr,
						  vma->end);
	v->name		= vma->name;

	vma->end	= vaddr;
	vma->page_lvl	= vmem_vma_piece_page_lvl(vma->page_lvl,
						   vma->start, vaddr);

	uk_list_add(&v->vma_list, &vma->vma_list);

	*new_vma = v;
	return 0;
}

static inline int vmem_vma_need_split(struct uk_vma *vma, __sz len,
				      unsigned long *attr)
{
	UK_ASSERT(vma);

	return (len > 0) && (!attr || (vma->attr != *attr));
}

static int vmem_vma_split_vmas(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
			       unsigned long *attr, struct uk_vma **start,
			       struct uk_vma **end, int strict)
{
	struct uk_vma *vma_start = __NULL, *vma_end, *vma;
	__vaddr_t vend;
	__sz left, right;
	int rc;

	UK_ASSERT(vas);
	UK_ASSERT(start);
	UK_ASSERT(end);

	/*
	 * We can have the following cases:
	 *
	 * AAAAAAAAA        AAAAAAAAA         AAAAAAAAA         AAAAAAAAA
	 * ^-------^        ^---^                 ^---^           ^---^
	 *
	 * AAA C BBB        AAA C BBB         AAA C BBB         AAA C BBB
	 * ^-------^         ^------^         ^------^           ^-----^
	 */
	rc = vmem_vma_find_range(vas, &vaddr, &len, &vma_start, &vma_end,
				 strict);
	if (unlikely(rc))
		return rc;

	vend  = vaddr + len;
	left  = vaddr - vma_start->start;
	right = vma_end->end - vend;

	if (vmem_vma_need_split(vma_start, left, attr)) {
		rc = vmem_vma_split(vma_start, vaddr, &vma);
		if (unlikely(rc))
			return rc;

		UK_ASSERT(vma);

		if (vma_start == vma_end)
			vma_end = vma;

		vma_start = vma;
	}

	if (likely(len > 0)) {
		if (vmem_vma_need_split(vma_end, right, attr)) {
			rc = vmem_vma_split(vma_end, vend, &vma);
			if (unlikely(rc)) {
				vmem_vma_try_merge(vma_start);
				return rc;
			}

			UK_ASSERT(vma);
		}
	} else {
		UK_ASSERT(vma_start == vma_end);
	}

	*start = vma_start;
	*end   = vma_end;

	return 0;
}

int uk_vma_op_deny_split(struct uk_vma *vma __unused, __vaddr_t vaddr __unused,
			 struct uk_vma **new_vma __unused)
{
	return -EPERM;
}

int uk_vma_op_deny_merge(struct uk_vma *vma __unused,
			 struct uk_vma *next __unused)
{
	return -EPERM;
}

int uk_vma_op_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len)
{
	UK_ASSERT(vaddr >= vma->start);
	UK_ASSERT(vaddr + len <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(len));

	return uk_paging_page_unmap(vma->vas->pt, vaddr,
				    len / UK_PAGING_PAGE_SIZE, 0);
}

static void vmem_vma_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len)
{
	int rc;

	UK_ASSERT(vma);

	UK_ASSERT(vaddr >= vma->start && vaddr < vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vaddr, MAX(vma->page_lvl,
						       UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(vaddr <= __VADDR_MAX - len);
	UK_ASSERT((vaddr + len) > vma->start && (vaddr + len) <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(len, MAX(vma->page_lvl,
						     UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(len > 0);

	rc = VMA_UNMAP(vma, vaddr, len);
	if (unlikely(rc)) {
		/* We consider a failure to unmap an address range as fatal
		 * to simplify error handling.
		 */
		UK_CRASH("Failed to unmap address range 0x%" __PRIvaddr
			 "-0x%" __PRIvaddr ": %d", vaddr, vaddr + len, rc);
	}
}

static void vmem_vma_unmap_and_free(struct uk_vma *vma)
{
	vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
	vmem_vma_destroy(vma);
}

static void vmem_vma_unmap_and_free_vmas(struct uk_vma *start,
					 struct uk_vma *end)
{
	struct uk_vma *vma = start, *next;

	UK_ASSERT(start);
	UK_ASSERT(end);

	/* It is safe now to unmap and free the VMAs */
	while (vma != end) {
		next = uk_list_next_entry(vma, vma_list);
		vmem_vma_unmap_and_free(vma);

		vma = next;
	}

	vmem_vma_unmap_and_free(end);
}

int uk_vma_unmap(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		 unsigned long flags)
{
	unsigned long irq_flags;
	int rc;

	irq_flags = vmem_vas_lock(vas);
	rc = uk_vma_unmap_locked(vas, vaddr, len, flags);
	vmem_vas_unlock(vas, irq_flags);

	return rc;
}

/* Called with vas->lock held. */
static int uk_vma_unmap_locked(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
			       unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	int rc;

	if (unlikely(len == 0))
		return 0;

	rc = vmem_vma_split_vmas(vas, vaddr, len, __NULL,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		if (rc == -ENOENT && !strict)
			return 0;

		return rc;
	}

	/* Unlink all VMAs starting from vma_start to vma_end */
	vma_start->vma_list.prev->next = vma_end->vma_list.next;
	vma_end->vma_list.next->prev   = vma_start->vma_list.prev;

	vmem_vma_unmap_and_free_vmas(vma_start, vma_end);

	return 0;
}

static __vaddr_t vmem_first_fit(struct uk_vas *vas, __vaddr_t base, __sz align,
				__sz len)
{
	__vaddr_t vaddr = base;
	struct uk_vma *cur;

	UK_ASSERT(vas);

	/* Since we are scanning the VAS for an empty address range, we need
	 * to be careful not to overflow. Checks are thus always active and not
	 * just asserts.
	 */
	uk_list_for_each_entry(cur, &vas->vma_list, vma_list) {
		if (unlikely(vaddr > __VADDR_MAX - align))
			return UK_PAGING_VADDR_INV;

		vaddr = ALIGN_UP(vaddr, align);

		if (unlikely(vaddr > __VADDR_MAX - len))
			return UK_PAGING_VADDR_INV;

		if (vaddr + len <= cur->start)
			return vaddr;

		vaddr = MAX(cur->end, base);
	}

	if (unlikely(vaddr > __VADDR_MAX - align))
		return UK_PAGING_VADDR_INV;

	return ALIGN_UP(vaddr, align);
}

static int vmem_mapx_populate(struct uk_pagetable *pt __unused,
			      __vaddr_t vaddr, __vaddr_t pt_vaddr __unused,
			      unsigned int level, __pte_t *pte, void *user)
{
	struct uk_vma *vma = (struct uk_vma *)user;
	struct uk_vm_fault fault = {
		.vaddr = vaddr,
		.vbase = vaddr,
		.len   = UK_PAGING_PAGE_Lx_SIZE(level),
		.paddr = UK_PAGING_PT_Lx_PTE_PADDR(*pte, level),
		.type  = UK_VMA_FAULT_SOFT | UK_VMA_FAULT_NONPRESENT,
		.pte   = *pte,
		.level = level,
		.regs  = __NULL,
	};
	int rc;

	UK_ASSERT(vma->ops);
	UK_ASSERT(vma->ops->fault);

	rc = vma->ops->fault(vma, &fault);
	if (unlikely(rc)) {
		if (rc == -ENOMEM)
			return UK_PAGING_PAGE_MAPX_ETOOBIG;

		return rc;
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(fault.paddr, fault.level));

	*pte = UK_PAGING_PT_Lx_PTE_SET_PADDR(fault.pte, fault.level,
					     fault.paddr);

	return 0;
}

int uk_vma_map(struct uk_vas *vas, __vaddr_t *vaddr, __sz len,
	       unsigned long attr, unsigned long flags, const char *name,
	       const struct uk_vma_ops *ops, void *args)
{
	unsigned long irq_flags;
	int rc;

	irq_flags = vmem_vas_lock(vas);
	rc = uk_vma_map_locked(vas, vaddr, len, attr, flags, name, ops, args);
	vmem_vas_unlock(vas, irq_flags);

	return rc;
}

/* Called with vas->lock held. */
static int uk_vma_map_locked(struct uk_vas *vas, __vaddr_t *vaddr, __sz len,
			     unsigned long attr, unsigned long flags,
			     const char *name,
			     const struct uk_vma_ops *ops, void *args)
{
	unsigned int order = UK_VMA_MAP_SIZE_TO_ORDER(flags);
	int rc, to_lvl, algn_lvl, strict;
	struct uk_vma *vma_start = __NULL;
	struct uk_vma *vma_end = __NULL;
	struct uk_vma *vma = __NULL;
	unsigned long extf;
	unsigned long flgs;
	__vaddr_t va, base;

	UK_ASSERT(vas);
	UK_ASSERT(vaddr);
	UK_ASSERT(ops);
	UK_ASSERT(len > 0);

	if (order > 0) {
		UK_ASSERT(order >= 12);

		to_lvl   = UK_PAGING_PAGE_SHIFT_Lx(order);
		algn_lvl = to_lvl;

		UK_ASSERT(UK_PAGING_PAGE_Lx_HAS(algn_lvl));
	} else {
		to_lvl   = -1;
		algn_lvl = UK_PAGING_PAGE_LEVEL;
	}

	if (unlikely(!UK_PAGING_PAGE_Lx_ALIGNED(len, algn_lvl)))
		return -EINVAL;

	va = *vaddr;
	if (va == UK_PAGING_VADDR_ANY) {
		/* Select the first virtual address range starting at the
		 * mapping base that can accommodate the requested VMA.
		 */
		base = (ops->get_base) ? ops->get_base(vas, args, flags) :
					 vas->vma_base;

		va = vmem_first_fit(vas, base, UK_PAGING_PAGE_Lx_SIZE(algn_lvl),
				    len);
		if (unlikely(va == UK_PAGING_VADDR_INV))
			return -ENOMEM;
	} else {
		if (unlikely(!UK_PAGING_PAGE_Lx_ALIGNED(va, algn_lvl)))
			return -EINVAL;

		/* The caller specified an exact address to map to. We only
		 * allow this if the mapping does not collide with other
		 * mappings. However, we enforce the new mapping if the replace
		 * flag is provided by unmapping everything in the range first.
		 */
		if ((vma_start = vmem_vma_find(vas, va, len))) {
			if (unlikely(!(flags & UK_VMA_MAP_REPLACE)))
				return -EEXIST;

			strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
			rc = vmem_vma_split_vmas(vas, va, len, __NULL,
						 &vma_start, &vma_end, strict);
			if (unlikely(rc))
				return rc;

			/* The range to be replaced is extended to the full
			 * boundaries of the VMAs we split above, so len may
			 * become larger than requested here.
			 */
			UK_ASSERT(vma_end->end > vma_start->start);
			len = vma_end->end - vma_start->start;
		}
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(va, algn_lvl));
	UK_ASSERT(va <= __VADDR_MAX - len);

	/* Applications can request invalid memory ranges in mmap. In case the
	 * address is not valid, then ENOMEM is the specfied error code.
	 * This should only happen rarely in practice, for example when JS
	 * engines (mozjs) do weird stuff to figure out the available address
	 * bits.
	 */
	if (unlikely(!uk_paging_vaddr_range_isvalid(va, len)))
		return -ENOMEM;

	/* Create a new VMA for the requested range. */
	if (ops->new) {
		/* Split also needs to allocate a new VMA */
		UK_ASSERT(ops->split);

		rc = ops->new(vas, va, len, args, attr, &flags, &vma);
		if (unlikely(rc))
			return rc;
	} else {
		vma = uk_malloc(vas->a, sizeof(struct uk_vma));
		if (unlikely(!vma))
			return -ENOMEM;

		vma->name = __NULL;
	}

	UK_ASSERT(vma);

	/* If this mapping replaces existing VMAs we now have to unmap them
	 * before we attempt to map the new VMA because this entail changes to
	 * the page table.
	 */
	if (vma_start) {
		UK_ASSERT(vma_end);

		/* Unlink all VMAs starting from vma_start to vma_end */
		vma_start->vma_list.prev->next = vma_end->vma_list.next;
		vma_end->vma_list.next->prev   = vma_start->vma_list.prev;

		vmem_vma_unmap_and_free_vmas(vma_start, vma_end);
	}

	UK_ASSERT(vmem_vma_find(vas, va, len) == __NULL);

	/* A replacement mapping may have grown len to the boundaries of the
	 * VMAs it replaces. Those boundaries are only 4 KiB-granular, so the
	 * requested page size may not fit the final range anymore: create
	 * the new VMA with a 4 KiB page-size preference in that case.
	 * [Ticket fc70fb9e58]
	 */
	if (to_lvl > UK_PAGING_PAGE_LEVEL &&
	    !UK_PAGING_PAGE_Lx_ALIGNED(len, to_lvl)) {
		to_lvl   = UK_PAGING_PAGE_LEVEL;
		algn_lvl = UK_PAGING_PAGE_LEVEL;
	}

	/* Extract extended flags */
	extf = flags & (UK_VMA_MAP_EXTF_MASK << UK_VMA_MAP_EXTF_SHIFT);

	UK_INIT_LIST_HEAD(&vma->vma_list);
	vma->start	= va;
	vma->end	= va + len;
	vma->vas	= vas;
	vma->ops	= ops;
	vma->attr	= attr;
	vma->flags	= extf;
	vma->page_lvl	= to_lvl;
	if (name)
		vma->name = name;

	if (flags & UK_VMA_MAP_UNINITIALIZED)
		vma->flags |= UK_VMA_FLAG_UNINITIALIZED;

	if (flags & UK_VMA_MAP_POPULATE) {
		UK_ASSERT(vma->ops->fault);

		if (vma->page_lvl >= 0) {
			/* Enforce desired page size when populating the VMA */
			flgs = UK_PAGING_PAGE_FLAG_SIZE(vma->page_lvl) |
				UK_PAGING_PAGE_FLAG_FORCE_SIZE;
		} else {
			flgs = 0;
		}

		rc = uk_paging_page_mapx(vas->pt, vma->start, 0,
					 len >> UK_PAGING_PAGE_Lx_SHIFT(algn_lvl),
					 vma->attr, flgs,
					 &(struct uk_paging_page_mapx){
						.map = vmem_mapx_populate,
						.ctx = vma,
					 });
		if (unlikely(rc)) {
			/* If the address range replaces existing mappings, we
			 * have an unrecoverable error and the address range
			 * will be empty!
			 */
			vmem_vma_destroy(vma);

			return rc;
		}
	}

	vmem_vma_insert(vas, vma);
	vmem_vma_try_merge(vma);

	*vaddr = va;
	return 0;
}

int uk_vma_op_set_attr(struct uk_vma *vma, unsigned long attr)
{
	unsigned long pgs = uk_vma_len(vma) / UK_PAGING_PAGE_SIZE;

	return uk_paging_page_set_attr(vma->vas->pt, vma->start, pgs, attr, 0);
}

static void vmem_vma_set_attr(struct uk_vma *vma, unsigned long attr)
{
	int rc;

	UK_ASSERT(vma);

	if (vma->attr == attr)
		return;

	/* Do not change attributes if there is no VMA handler for this */
	if (!vma->ops->set_attr)
		return;

	rc = VMA_SETATTR(vma, attr);
	if (unlikely(rc)) {
		/* We consider a failure to set attributes in an address range
		 * as fatal to simplify error handling. In contrast to unmap(),
		 * this can be changed if necessary.
		 */
		UK_CRASH("Failed to set attributes in address range "
			 "0x%" __PRIvaddr "-0x%" __PRIvaddr " to 0x%lx: %d",
			 vma->start, vma->end, attr, rc);
	}

	vma->attr = attr;
}

static void vmem_vma_set_attr_vmas(struct uk_vma *start, struct uk_vma *end,
				   unsigned long attr)
{
	struct uk_vma *vma = start;

	UK_ASSERT(start);
	UK_ASSERT(end);

	while (vma != end) {
		vmem_vma_set_attr(vma, attr);
		vma = uk_list_next_entry(vma, vma_list);
	}

	vmem_vma_set_attr(end, attr);

	/* Do a second pass and try to merge VMAs */
	vma = vmem_vma_try_merge_with_next(end);
	UK_ASSERT(vma == end);

	vma = start;
	while (vma != end) {
		vma = vmem_vma_try_merge_with_prev(vma);
		vma = uk_list_next_entry(vma, vma_list);
	}

	vmem_vma_try_merge_with_prev(end);
}

int uk_vma_set_attr(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		    unsigned long attr, unsigned long flags)
{
	unsigned long irq_flags;
	int rc;

	irq_flags = vmem_vas_lock(vas);
	rc = uk_vma_set_attr_locked(vas, vaddr, len, attr, flags);
	vmem_vas_unlock(vas, irq_flags);

	return rc;
}

/* Called with vas->lock held. */
static int uk_vma_set_attr_locked(struct uk_vas *vas, __vaddr_t vaddr,
				  __sz len, unsigned long attr,
				  unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	int rc;

	if (unlikely(len == 0))
		return 0;

	rc = vmem_vma_split_vmas(vas, vaddr, len, &attr,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		if (rc == -ENOENT && !strict)
			return 0;

		return rc;
	}

	vmem_vma_set_attr_vmas(vma_start, vma_end, attr);

	return 0;
}

static int vmem_mapx_advise(struct uk_pagetable *pt,
			    __vaddr_t vaddr, __vaddr_t pt_vaddr,
			    unsigned int level, __pte_t *pte, void *user)
{
	__pte_t opte;
	int rc;

	/* With advise it can happen that we get calls for pages already
	 * present. Just ignore these.
	 */
	rc = uk_paging_pte_read(pt_vaddr, level,
				UK_PAGING_PT_Lx_IDX(vaddr, level), &opte);
	if (unlikely(rc))
		return rc;

	if (UK_PAGING_PT_Lx_PTE_PRESENT(opte, level))
		return UK_PAGING_PAGE_MAPX_ESKIP;

	return vmem_mapx_populate(pt, vaddr, pt_vaddr, level, pte, user);
}

int uk_vma_op_advise(struct uk_vma *vma, __vaddr_t vaddr, __sz len,
		     unsigned long advice)
{
	unsigned int lvl;
	unsigned long flgs;
	int rc;

	/* WILLNEED takes precedence over DONTNEED */
	if (advice & UK_VMA_ADV_WILLNEED) {
		if (vma->page_lvl >= 0) {
			flgs = UK_PAGING_PAGE_FLAG_SIZE(vma->page_lvl) |
				UK_PAGING_PAGE_FLAG_FORCE_SIZE;
			lvl  = vma->page_lvl;
		} else {
			flgs = 0;
			lvl  = UK_PAGING_PAGE_LEVEL;
		}

		rc = uk_paging_page_mapx(vma->vas->pt, vaddr, 0,
					 len >> UK_PAGING_PAGE_Lx_SHIFT(lvl),
					 vma->attr, flgs,
					 &(struct uk_paging_page_mapx){
						.map = vmem_mapx_advise,
						.ctx = vma,
					 });
		if (unlikely(rc))
			return rc;
	} else if (advice & UK_VMA_ADV_DONTNEED) {
		/* Note: We are using the same semantic as Linux here, where
		 * DONTNEED means we will actually free the physical memory and
		 * not only swap it out.
		 */
		rc = uk_vma_op_unmap(vma, vaddr, len);
		if (unlikely(rc))
			return rc;
	}

	/* Add further advices here */

	return 0;
}

static int vmem_vma_advise(struct uk_vma *vma, __vaddr_t vaddr, __sz len,
			   unsigned long advice)
{
	UK_ASSERT(vma);
	UK_ASSERT(vaddr <= __VADDR_MAX - len);
	UK_ASSERT(vaddr >= vma->start && vaddr + len <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vaddr, MAX(vma->page_lvl,
						       UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(len, MAX(vma->page_lvl,
						     UK_PAGING_PAGE_LEVEL)));

	return VMA_ADVISE(vma, vaddr, len, advice);
}

int uk_vma_advise(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		  unsigned long advice, unsigned long flags)
{
	unsigned long irq_flags;
	int rc;

	irq_flags = vmem_vas_lock(vas);
	rc = uk_vma_advise_locked(vas, vaddr, len, advice, flags);
	vmem_vas_unlock(vas, irq_flags);

	return rc;
}

/* Called with vas->lock held. */
static int uk_vma_advise_locked(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
				unsigned long advice, unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end, *vma;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	__vaddr_t vend;
	int rc;

	if (unlikely(len == 0))
		return 0;

	rc = vmem_vma_find_range(vas, &vaddr, &len,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		if (rc == -ENOENT && !strict)
			return 0;

		return rc;
	}

	vend = vaddr + len;
	vma  = vma_start;
	while (vma != vma_end) {
		rc = vmem_vma_advise(vma, vaddr, vma->end - vaddr, advice);
		if (unlikely(rc))
			return rc;

		vma   = uk_list_next_entry(vma, vma_list);
		vaddr = vma->start;
	}

	return vmem_vma_advise(vma, vaddr, vend - vaddr, advice);
}

#ifdef CONFIG_LIBUKPAGING
static inline int vmem_largest_level(__vaddr_t vaddr, __sz len,
				   unsigned int max_lvl)
{
	unsigned int lvl = max_lvl;

	while (lvl > UK_PAGING_PAGE_LEVEL) {
		if (UK_PAGING_PAGE_Lx_HAS(lvl) &&
		    UK_PAGING_PAGE_Lx_ALIGNED(vaddr, lvl) &&
		    UK_PAGING_PAGE_Lx_SIZE(lvl) <= len)
			return lvl;

		lvl--;
	}

	return lvl;
}

static inline int vmem_access_allowed(unsigned long attr,
				      unsigned int faulttype)
{
	switch (faulttype & UK_VMA_FAULT_ACCESSTYPE) {
	case UK_VMA_FAULT_READ:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_READ);
	case UK_VMA_FAULT_WRITE:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE);
	case UK_VMA_FAULT_EXEC:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_EXEC);
	}

	return 0;
}

struct mapx_pagefault_ctx {
	/** Faulting virtual address */
	__vaddr_t vaddr;
	/** Type of the fault */
	unsigned int type;
	/** Trap frame */
	struct uk_lcpu_regs *regs;
	/** VMA in which the fault happens */
	struct uk_vma *vma;
};

static int vmem_mapx_pagefault(struct uk_pagetable *pt __unused,
			       __vaddr_t vaddr, __vaddr_t pt_vaddr,
			       unsigned int level, __pte_t *pte, void *user)
{
	struct mapx_pagefault_ctx *ctx = (struct mapx_pagefault_ctx *)user;
	__pte_t opte;
	struct uk_vm_fault fault = {
		.vaddr = ctx->vaddr,
		.vbase = vaddr,
		.len   = UK_PAGING_PAGE_Lx_SIZE(level),
		.paddr = UK_PAGING_PT_Lx_PTE_PADDR(*pte, level),
		.type  = ctx->type,
		.pte   = *pte,
		.level = level,
		.regs  = ctx->regs,
	};
	int rc;

	UK_ASSERT(ctx->vma->ops);
	UK_ASSERT(ctx->vma->ops->fault);

	/* A mapping operation on another CPU (e.g. a REPLACE remap
	 * serialized on this same lock) can have populated this leaf
	 * between the hardware fault and our locked walk. The access
	 * is then spurious: retrying it hits the live mapping. Do NOT
	 * populate a fresh frame here - SET_PADDR would redirect the
	 * live mapping to a zero page and orphan the frame the
	 * remapper already filled through it.
	 */
	rc = uk_paging_pte_read(pt_vaddr, level,
				UK_PAGING_PT_Lx_IDX(vaddr, level), &opte);
	if (unlikely(rc))
		return rc;
	if (UK_PAGING_PT_Lx_PTE_PRESENT(opte, level))
		return UK_PAGING_PAGE_MAPX_ESKIP;

	rc = ctx->vma->ops->fault(ctx->vma, &fault);
	if (unlikely(rc)) {
		if (rc == -ENOMEM)
			return UK_PAGING_PAGE_MAPX_ETOOBIG;

		return rc;
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(fault.paddr, fault.level));

	*pte = UK_PAGING_PT_Lx_PTE_SET_PADDR(fault.pte, fault.level,
					     fault.paddr);

	return 0;
}

int vmem_pagefault(__vaddr_t vaddr, unsigned int type,
		   struct uk_lcpu_regs *regs)
{
	struct uk_vas *vas;
	unsigned long irq_flags;
	int rc;

	/* Check if a virtual address space is set */
	vas = uk_vas_get_active();
	if (unlikely(!vas || vas->flags & UK_VAS_FLAG_NO_PAGING))
		return -EFAULT;

	irq_flags = vmem_vas_lock(vas);
	rc = vmem_pagefault_locked(vas, vaddr, type, regs);
	vmem_vas_unlock(vas, irq_flags);

	return rc;
}

/* Called with vas->lock held. */
static int vmem_pagefault_locked(struct uk_vas *vas, __vaddr_t vaddr,
				 unsigned int type,
				 struct uk_lcpu_regs *regs)
{
	const unsigned int demand_lvl =
		UK_PAGING_PAGE_SHIFT_Lx(CONFIG_LIBUKVMEM_DEMAND_PAGE_IN_SIZE);
	struct uk_pagetable *pt;
	struct mapx_pagefault_ctx ctx = {
		.vaddr = vaddr,
		.type  = type,
		.regs  = regs,
	};
	struct uk_paging_page_mapx mapx = {
		.map = vmem_mapx_pagefault,
		.ctx = &ctx,
	};
	__vaddr_t vbase;
	unsigned int lvl = UK_PAGING_PAGE_LEVEL;
	unsigned long flags;
	int rc;

	/* If the page fault was caused by an access to a region not covered by
	 * a virtual memory area, fail early.
	 */
	ctx.vma = vmem_vma_find(vas, vaddr, 0);
	if (unlikely(!ctx.vma))
		return -EFAULT;

	UK_ASSERT(vaddr >= ctx.vma->start && vaddr < ctx.vma->end);

	/* Fail if the access is not compatible with the VMA's settings */
	if (unlikely(!vmem_access_allowed(ctx.vma->attr, type)))
		return -EFAULT;

	/* Fail early if the VMA does not have a fault handler */
	if (unlikely(!ctx.vma->ops->fault))
		return -EFAULT;

	UK_ASSERT(ctx.vma->vas);
	UK_ASSERT(ctx.vma->vas->pt);
	pt = ctx.vma->vas->pt;

	/* Find the page level at which we want to page-in. If the VMA does not
	 * enforce a specific page size and the configuration allows to page-in
	 * large pages, we first check up to which level we find page tables.
	 * We cannot create pages larger than that. Afterwards, we adjust
	 * according to alignment and VMA boundaries.
	 */
	if (ctx.vma->page_lvl < 0 && demand_lvl > UK_PAGING_PAGE_LEVEL) {
		rc = uk_paging_pt_walk(pt, vaddr, &lvl, __NULL, __NULL);
		if (unlikely(rc))
			return rc;

		vbase = MAX(UK_PAGING_PAGE_Lx_ALIGN_DOWN(vaddr, lvl),
			    ctx.vma->start);

		lvl = vmem_largest_level(vbase, ctx.vma->end - vbase,
					 MIN(lvl, demand_lvl));

		flags = UK_PAGING_PAGE_FLAG_FORCE_SIZE;
	} else {
		lvl   = MAX(ctx.vma->page_lvl, UK_PAGING_PAGE_LEVEL);
		flags = 0;
	}

	vbase = UK_PAGING_PAGE_Lx_ALIGN_DOWN(vaddr, lvl);

	UK_ASSERT(vbase >= ctx.vma->start &&
		  vbase < ctx.vma->end);
	UK_ASSERT(vbase <= __VADDR_MAX - UK_PAGING_PAGE_Lx_SIZE(lvl));
	UK_ASSERT(vbase + UK_PAGING_PAGE_Lx_SIZE(lvl) >= ctx.vma->start &&
		  vbase + UK_PAGING_PAGE_Lx_SIZE(lvl) <= ctx.vma->end);

	return uk_paging_page_mapx(pt, vbase, 0, 1, ctx.vma->attr,
				UK_PAGING_PAGE_FLAG_SIZE(lvl) | flags, &mapx);
}
#endif /* CONFIG_LIBUKPAGING */
