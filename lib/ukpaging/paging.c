/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2021, Karlsruhe Institute of Technology (KIT).
 *                     All rights reserved.
 * Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* API based on prototype for virtual memory by:
 * Stefan Teodorescu <stefanl.teodorescu@gmail.com>
 * See https://github.com/unikraft/unikraft/pull/247
 */

#include <string.h>
#include <errno.h>

#include <uk/config.h>
#include <uk/arch/limits.h>
#include <uk/assert.h>
#include <uk/crash.h>
#include <uk/essentials.h>
#include <uk/falloc.h>
#include <uk/atomic.h>
#include <uk/lcpu.h>
#include <uk/paging/arch.h>
#include <uk/paging.h>
#include <uk/pt.h>
#include <uk/arch/spinlock.h>
#include <uk/lcpu.h>

/* Page-table mutation bodies, wrapped by the public entries below. */
static int uk_paging_page_mapx_inner(struct uk_pagetable *pt, __vaddr_t vaddr,
				     __paddr_t paddr, unsigned long pages,
				     unsigned long attr, unsigned long flags,
				     struct uk_paging_page_mapx *mapx);
static int uk_paging_page_unmap_inner(struct uk_pagetable *pt, __vaddr_t vaddr,
				      unsigned long pages, unsigned long flags);
static int uk_paging_page_set_attr_inner(struct uk_pagetable *pt,
					 __vaddr_t vaddr, unsigned long pages,
					 unsigned long new_attr,
					 unsigned long flags);
#include <uk/plat/memory.h>
#include <uk/plat/time.h>
#include <uk/print.h>
#if CONFIG_LIBUKLOCKSTAT
#include <uk/lockstat.h>
#endif
#include <uk/pcpuvar.h>
#include <uk/intctlr.h>
#include <uk/pal/except.h>

/* [Ticket 8921c68fee] Cross-CPU TLB coherence: generation counter
 * with self-fencing.
 *
 * IPI-based shootdown cannot be made reliable here: a CPU spinning on
 * the VAS or paging spinlock has IRQs masked and cannot take the IPI
 * (the bounded wait then frees frames under a still-stale remote TLB),
 * and uk_lcpu_run() skips HALTED CPUs entirely, so an idle CPU woken
 * by the work stealer can execute an unbounded amount of code through
 * stale writable translations into frames that were freed and recycled
 * - the silent cross-CPU corruption this fixes.
 *
 * Instead every invalidation of an active page table bumps a global
 * generation after flushing this CPU's TLB. Every CPU that is about
 * to run a thread, enter a syscall, or touch the page tables compares
 * its acknowledged generation and reloads its whole TLB if it is
 * behind. That is IRQ-mask-safe, halt-safe, lock-free, and needs no
 * cross-CPU delivery at all.
 */
#if CONFIG_HAVE_SMP
static volatile __u64 pg_sd_gen;

static unsigned int pg_sd_active_logged;

static struct {
	struct uk_lcpu *cpu;
	__u64 acked;
	/* Set while this CPU spins for paging_lock. Its own fence only
	 * runs right after acquisition (before any translation use), so
	 * a waiter cannot consume a stale entry before acknowledging:
	 * the epoch gate must not wait for it - the unmapping CPU holds
	 * the very lock the waiter needs, so gating on it livelocks into
	 * forced immediate release. [Ticket 8921c68fee]
	 */
	volatile int locking;
	/* Halted CPUs execute no translation at all and cannot use a
	 * stale entry: the wake path fences in schedule() before any
	 * thread runs and reaches no user mapping earlier. ISR and
	 * idle code between halt and that fence touches only kernel
	 * and eagerly-mapped heap frames, which are never recycled.
	 * Gating on a halted row would pin min_ack for the whole halt
	 * (a boot-time bulk unmap outran even the 10 ms halt bound and
	 * livelocked into forced release - the variant-P fix).
	 */
	volatile int halted;
	/* Platform cpu id for IPI targeting (stored at registration).
	 */
	__u64 cpuid;
} pg_sd_ack[CONFIG_UKPLAT_CPU_MAXCOUNT];

/* One owner per row: registration via CAS, writes to .acked after
 * that only ever happen on the owning CPU.
 */
static void pg_sd_ipi_init(void);

/* DBG: IPI path telemetry (read via uk_paging_sd_stats). */
static volatile __u64 pg_sd_ipi_sent, pg_sd_ipi_rxcnt, pg_sd_ipi_err;

void uk_paging_sd_stats(__u64 *sent, __u64 *rx, __u64 *err, __u64 *gen,
			__u64 *acks, unsigned int n)
{
	unsigned int i;

	if (sent)
		*sent = pg_sd_ipi_sent;
	if (rx)
		*rx = pg_sd_ipi_rxcnt;
	if (err)
		*err = pg_sd_ipi_err;
	if (gen)
		*gen = pg_sd_gen;
	if (acks)
		for (i = 0; i < n && i < ARRAY_SIZE(pg_sd_ack); i++)
			acks[i] = pg_sd_ack[i].acked;
}

static __u64 *pg_sd_my_slot(void)
{
	struct uk_lcpu *me = uk_lcpu_get_current();
	unsigned int i;

	if (!me)
		return NULL;

	for (i = 0; i < ARRAY_SIZE(pg_sd_ack); i++) {
		if (pg_sd_ack[i].cpu == me)
			return &pg_sd_ack[i].acked;
		if (pg_sd_ack[i].cpu == NULL &&
		    uk_compare_exchange_sync(&pg_sd_ack[i].cpu, NULL, me) ==
			me) {
			pg_sd_ack[i].cpuid =
			    uk_pcpuvar_current_get(uk_pcpuvar_cpu_id);
			pg_sd_ipi_init();
			/* One row per CPU, every boot: this is the
			 * expected registration path, not a warning.
			 * [Ticket 2a5e51cdf1]
			 */
			uk_pr_debug(
			    "paging: ack row %u registered cpu=%p state=%d\n",
			    i, (void *)me, me->state);
			return &pg_sd_ack[i].acked;
		}
	}
	uk_pr_err("paging: ack table full (cpu=%p) - this CPU is NOT gated\n",
		  (void *)me);
	return NULL; /* more CPUs than CONFIG_UKPLAT_CPU_MAXCOUNT */
}

/* Fire-and-forget shootdown IPI.
 *
 * Fences alone cannot close the reader-side window: the
 * scheduler is cooperative, so a thread running pure user code
 * (JVM mutators over GC-recycled regions) reaches no safe point
 * for an unbounded time and keeps translating through a stale
 * entry - after the region is remapped it reads the OLD frame
 * (zero or foreign data): the deterministic class-parser deaths.
 * Only invalidating the remote TLB fixes it. Waiting for that
 * in-line (variant K) storms on IRQ-masked and halted CPUs, so
 * we never wait: send to every running registered CPU, the
 * handler flushes and acknowledges, and the epoch gate recycles
 * frames only once those acks land. Halted and lock-waiting
 * CPUs need no IPI: they use no translation until their next
 * fence (halt wake path and paging/vas lock acquisition fence
 * before any use).
 */
static int pg_sd_ipi_rx(void *args __maybe_unused)
{
	__u64 *acked;
	__u64 g;

	pg_sd_ipi_rxcnt++;

	/* [Ticket 8921c68fee] Sample the generation BEFORE the flush and
	 * ack exactly that value. Reading pg_sd_gen after the flush would
	 * over-ack: a concurrent shootdown on another CPU can bump the
	 * generation (its PTE clear is already visible or about to be)
	 * between our flush and our read. Acking that newer generation
	 * with no flush covering its PTE clear satisfies the epoch gate
	 * (min_ack >= g) and recycles the frame while this CPU still
	 * holds - and reloads - stale leaf entries, writing through
	 * them into a frame the buddy already relinked onto its free
	 * list. That is the boot-time heap-arena corruption class.
	 */
	acked = pg_sd_my_slot();
	g = pg_sd_gen; /* volatile read: value before flush */
	uk_pal_tlb_flush();
	uk_arch_wmb();
	if (acked)
		*acked = g;

	return 0;
}

static void pg_sd_ipi_init(void)
{
	static volatile int done;
	int rc;

	if (uk_load_n(&done))
		return;
	rc = uk_intctlr_irq_register(CONFIG_LIBUKLCPU_SHOOTDOWN_IRQ,
				     pg_sd_ipi_rx, NULL);
	if (rc == 0)
		uk_store_n(&done, 1);
	else
		uk_pr_warn("paging: shootdown IRQ register failed (%d)\n", rc);
}

static void pg_sd_ipi_send(void)
{
	struct uk_lcpu *me = uk_lcpu_get_current();
	unsigned int i;
	int rc;

	for (i = 0; i < ARRAY_SIZE(pg_sd_ack); i++) {
		if (!pg_sd_ack[i].cpu || pg_sd_ack[i].cpu == me)
			continue;
		if (pg_sd_ack[i].halted || pg_sd_ack[i].locking)
			continue;
		if (pg_sd_ack[i].cpu->state < UK_LCPU_STATE_INIT)
			continue;
		rc = uk_pal_except_send_ipi(pg_sd_ack[i].cpuid,
					    CONFIG_LIBUKLCPU_SHOOTDOWN_IRQ);
		if (unlikely(rc)) {
			if (pg_sd_ipi_err++ < 5)
				uk_pr_warn(
				    "paging: shootdown IPI to cpu%llu failed "
				    "(%d)\n",
				    (unsigned long long)pg_sd_ack[i].cpuid, rc);
		} else
			pg_sd_ipi_sent++;
	}
}

/* Returns the new generation, or 0 for an inactive page table
 * (no CPU executes it, so nothing can hold stale translations).
 */
static __u64 uk_paging_tlb_shootdown(struct uk_pagetable *pt)
{
	__u64 *acked;
	__u64 g;

	/* Inactive page tables are not being executed by any CPU, so
	 * no stale translations can exist for them.
	 */
	if (unlikely(!uk_pt_isactive(&pt->pt)))
		return 0;

	/* First shootdowns on an ACTIVE page table are normal SMP
	 * operation (epoch self-fence on schedule/syscall/halt); the
	 * first-4 cap stays so a debug-level boot log does not spam
	 * under load. [Ticket 2a5e51cdf1]
	 */
	if (pg_sd_active_logged++ < 4)
		uk_pr_debug("paging: shootdown on ACTIVE pt=%p\n", (void *)pt);
	g = (__u64)__sync_add_and_fetch(&pg_sd_gen, 1);

	uk_pal_tlb_flush();

	acked = pg_sd_my_slot();
	if (acked)
		*acked = g;

	/* Invalidate remote TLBs now (async): reader-side correctness
	 * while the epoch gate protects the allocator side.
	 */
	pg_sd_ipi_send();

	return g;
}

static void pg_pend_try_release(void);
static void pg_pend_release_pt(struct uk_pagetable *pt);

/* Flag this CPU as halted (1) or running (0) to the epoch gate.
 * Call before hlt and right after waking; only the owner CPU
 * ever writes its row. [Ticket 8921c68fee]
 */
void uk_paging_tlb_halted_set(int halted)
{
#if CONFIG_HAVE_SMP
	struct uk_lcpu *me = uk_lcpu_get_current();
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pg_sd_ack); i++)
		if (pg_sd_ack[i].cpu == me) {
			pg_sd_ack[i].halted = halted;
			break;
		}
#else  /* !CONFIG_HAVE_SMP */
	(void)halted;
#endif /* CONFIG_HAVE_SMP */
}

/* [Ticket 8921c68fee] Silent forensics rings, printed by the
 * preemptible watchdog thread only (never from these paths).
 */
struct pgsd_trace {
	__u64 g;
	__snsec t0;
	__snsec t1;
	unsigned long min_ack;
	int done;
};
#define PGSD_TR 16
static struct pgsd_trace pgsd_tr[PGSD_TR];
static volatile unsigned int pgsd_tr_n;
static volatile unsigned long pgsd_fence_acks;
static volatile __u64 pgsd_fence_last;
static volatile unsigned long pglock_acq, pglock_rel;
/* [Ticket 8921c68fee] Silent paging-lock owner identity: recorded on
 * every successful acquire, cleared on release. Read live from the
 * hypervisor when the lock is observed held forever; never printed
 * from these paths (poison pattern).
 */
static volatile unsigned int pglock_owner_cpu = 0xffff;
static volatile unsigned long pglock_stuck;

static volatile __u64 pglock_owner_ra;
static volatile void *pglock_owner_tid;
static char pglock_owner_name[24];

static volatile unsigned int pglock_acq_cpu, pglock_rel_cpu;
static unsigned long pg_pend_leaked_dbg(void);
static volatile unsigned int pglock_held;
static volatile unsigned long pglock_held_ns;
static volatile __snsec pglock_t0;

#include <uk/thread.h>
#include <uk/sched.h>
#include <uk/arch/time.h>

void uk_paging_tlb_self_fence(void)
{
	__u64 *acked;
	__u64 g;

	/* Running again (we are on the owner CPU). */
	uk_paging_tlb_halted_set(0);

	g = pg_sd_gen; /* volatile read */

	acked = pg_sd_my_slot();
	if (acked && g && *acked < g) {
		uk_pal_tlb_flush();
		uk_arch_wmb();
		*acked = g;
		pgsd_fence_acks++;
		pgsd_fence_last = g;
	}

	/* [Ticket 8921c68fee] Reaching a safe point is also the moment
	 * epoch-deferred frames may become releasable: this CPU will
	 * not use stale translations anymore and other CPUs that
	 * acknowledged the epoch will not either.
	 */
	pg_pend_try_release();
}
#else  /* !CONFIG_HAVE_SMP */
static __u64 uk_paging_tlb_shootdown(struct uk_pagetable *pt)
{
	if (uk_pt_isactive(&pt->pt))
		uk_pal_tlb_flush();
	return 0;
}

void uk_paging_tlb_self_fence(void) {}
void uk_paging_tlb_halted_set(int halted __unused) {}

/* [Ticket abea1ee174] posix-process' fatal-fault handler reads the
 * shootdown telemetry unconditionally; with no SMP there is none, so
 * serve zeroes. Keeps !CONFIG_HAVE_SMP builds with
 * CONFIG_LIBPOSIX_PROCESS_SIGNAL=y linkable.
 */
void uk_paging_sd_stats(__u64 *sent, __u64 *rx, __u64 *err, __u64 *gen,
			__u64 *acks, unsigned int n)
{
	unsigned int i;

	if (sent)
		*sent = 0;
	if (rx)
		*rx = 0;
	if (err)
		*err = 0;
	if (gen)
		*gen = 0;
	for (i = 0; acks && i < n; i++)
		acks[i] = 0;
}
#endif /* CONFIG_HAVE_SMP */

/* Forward declarations */
static inline int pg_pt_alloc(struct uk_pagetable *pt, __vaddr_t *pt_vaddr,
			      __paddr_t *pt_paddr, unsigned int level);

static inline void pg_pt_free(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			      unsigned int level);

static int pg_page_split(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			 __vaddr_t vaddr, unsigned int level);

#if CONFIG_HAVE_SMP
static void pg_sd_sync_pt(struct uk_pagetable *pt);
#endif /* CONFIG_HAVE_SMP */

static int pg_page_mapx(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			unsigned int level, __vaddr_t vaddr, __paddr_t paddr,
			__sz len, unsigned long attr, unsigned long flags,
			__pte_t tmpl, unsigned int tmpl_level,
			struct uk_paging_page_mapx *mapx);

static int pg_page_unmap(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			 unsigned int level, __vaddr_t vaddr, __sz len,
			 unsigned long flags);

/* Returns the virtual address of the page table that a PTE links to */
static inline __vaddr_t pg_pte_to_vaddr(__pte_t pte,
					unsigned int level __maybe_unused)
{
	return uk_pt_frame_vaddr(UK_PAL_PT_Lx_PTE_PADDR(pte, level));
}

#ifdef CONFIG_LIBUKPAGING_STATS
/* Don't update stats */
#define UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP 0x80000000
#endif /* CONFIG_LIBUKPAGING_STATS */

/* The largest level for which UK_PAL_PAGE_Lx_HAS() returns a non-zero value,
 * that is the largest level which can map a page.
 */
static unsigned int pg_page_largest_level = UK_PAL_PAGE_LEVEL;

/*
 * Pointer to currently active page table.
 * TODO: With SMP support, this should move to a CPU-local variable or we
 * need a way to derive the struct pagetable pointer from the configured
 * HW page table base pointer.
 */
static struct uk_pagetable kernel_pt;
static struct uk_pagetable *pg_active_pt;

struct uk_pagetable *uk_paging_pt_get_active(void)
{
	return pg_active_pt;
}

int uk_paging_pt_set_active(struct uk_pagetable *pt)
{
	int rc;

	rc = uk_pt_activate(&pt->pt);
	if (rc)
		return rc;

	pg_active_pt = pt;

	return 0;
}

static int pg_pt_clone(struct uk_pagetable *pt_dst, struct uk_pagetable *pt_src,
		       unsigned long flags)
{
	unsigned int lvl = UK_PAL_PT_LEVELS - 1;
	__vaddr_t pt_vaddr_scache[UK_PAL_PT_LEVELS];
	__vaddr_t pt_vaddr_dcache[UK_PAL_PT_LEVELS];
	__vaddr_t pt_svaddr, pt_dvaddr;
	__paddr_t pt_dpaddr, pt_dpaddr_root;
	__pte_t pte;
	unsigned int pte_idx_cache[UK_PAL_PT_LEVELS];
	unsigned int pte_idx = 0;
	int rc;

	UK_ASSERT(uk_pt_vbase(&pt_src->pt) != UK_PAL_VADDR_INV);
	UK_ASSERT(uk_pt_pbase(&pt_src->pt) != UK_PAL_PADDR_INV);

	if (pt_dst != pt_src)
		memset(pt_dst, 0, sizeof(struct uk_pagetable));

	/* Use the same frame allocator for the new page table */
	pt_dst->fa = pt_src->fa;

	pt_svaddr = uk_pt_vbase(&pt_src->pt);
	pt_vaddr_scache[lvl] = pt_svaddr;

	/* Allocate a new top-level page table */
	rc = pg_pt_alloc(pt_dst, &pt_dvaddr, &pt_dpaddr_root, lvl);
	if (unlikely(rc))
		return rc;

	pt_vaddr_dcache[lvl] = pt_dvaddr;

	/* We should create a new page table hierarchy instead of doing a deep
	 * copy of the entire source page table. Cancel the copy. Note that
	 * this page table will be completely empty and thus do not map any
	 * code or data segments of the kernel.
	 */
	if (flags & UK_PAGING_PAGE_FLAG_CLONE_NEW)
		goto EXIT;

	do {
		rc = uk_pt_pte_read_at(&pt_src->pt, pt_svaddr, lvl, pte_idx,
				       &pte);
		if (unlikely(rc))
			goto EXIT_FREE;

		/* This is a page table. Copy it and descent. */
		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl) &&
		    !UK_PAL_PAGE_Lx_IS(pte, lvl)) {
			rc = pg_pt_alloc(pt_dst, &pt_dvaddr, &pt_dpaddr,
					 lvl - 1);
			if (unlikely(rc))
				goto EXIT_FREE;

			pt_svaddr = pg_pte_to_vaddr(pte, lvl);

			/* Set the PTE in the destination page table to point
			 * to the copy of the lower-level page table
			 */
			pte = uk_pal_pt_pte_create(pt_dpaddr, lvl, pte, lvl);

			rc = uk_pt_pte_write_at(&pt_dst->pt,
						pt_vaddr_dcache[lvl], lvl,
						pte_idx, UK_PAL_VADDR_INV, pte);
			if (unlikely(rc)) {
				pg_pt_free(pt_dst, pt_dvaddr, lvl - 1);
				goto EXIT_FREE;
			}

			pte_idx_cache[lvl] = pte_idx;

			UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
			lvl--;

			pt_vaddr_scache[lvl] = pt_svaddr;
			pt_vaddr_dcache[lvl] = pt_dvaddr;

			pte_idx = 0;
			continue;
		}

#ifdef CONFIG_LIBUKPAGING_STATS
		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
			UK_ASSERT(UK_PAL_PAGE_Lx_IS(pte, lvl));
			pt_dst->nr_lx_pages[lvl]++;
		}
#endif /* CONFIG_LIBUKPAGING_STATS */

		/* Copy whatever PTE we have here */
		rc = uk_pt_pte_write_at(&pt_dst->pt, pt_dvaddr, lvl, pte_idx,
					UK_PAL_VADDR_INV, pte);
		if (unlikely(rc))
			goto EXIT_FREE;

		/* At this point we reached the last PTE in this page table and
		 * we have to walk up one level again.
		 */
		if (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) {
			do {
				/* If we reached the top level, stop. */
				if (lvl == UK_PAL_PT_LEVELS - 1)
					break;

				/* Go up one level */
				pte_idx = pte_idx_cache[++lvl];
				UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));
			} while (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1);

			pt_svaddr = pt_vaddr_scache[lvl];
			pt_dvaddr = pt_vaddr_dcache[lvl];
		}

		pte_idx++;
	} while (pte_idx < UK_PAL_PT_Lx_PTES(lvl));

EXIT:
	UK_ASSERT(lvl == UK_PAL_PT_LEVELS - 1);

	/* We successfully created a new page table hierarchy. Now assign it to
	 * the destination page table. We do not free any existing page tables,
	 * but assume that the caller provided us an uninitialized page table or
	 * dst and src are the same.
	 */
	rc = uk_pt_init(&pt_dst->pt, pt_dpaddr_root);
	if (unlikely(rc))
		goto EXIT_FREE;

	return 0;

EXIT_FREE:
	pg_page_unmap(pt_dst, pt_vaddr_dcache[UK_PAL_PT_LEVELS - 1],
		      UK_PAL_PT_LEVELS - 1, UK_PAL_VADDR_INV, __SZ_MAX,
		      UK_PAGING_PAGE_FLAG_KEEP_FRAMES);

	pg_pt_free(pt_dst, pt_vaddr_dcache[UK_PAL_PT_LEVELS - 1],
		   UK_PAL_PT_LEVELS - 1);

	return rc;
}

int uk_paging_pt_init(struct uk_pagetable *pt, __paddr_t start, __sz len)
{
	static __u8 initialized; /* = 0 on startup */
	unsigned int lvl;
	__vaddr_t pt_vaddr;
	__paddr_t pt_paddr;
	int rc;

	/* If this is the first time we setup a new page table, perform
	 * architecture-dependent initialization of the paging API
	 */
	if (!initialized) {
		rc = uk_pal_paging_init();
		if (unlikely(rc))
			return rc;

		/* Find out largest supported level that can map a page */
		for (lvl = UK_PAL_PT_LEVELS - 1; lvl > UK_PAL_PAGE_LEVEL; lvl--)
			if (UK_PAL_PAGE_Lx_HAS(lvl)) {
				pg_page_largest_level = lvl;
				break;
			}

		initialized = 1;
	}

	UK_ASSERT(start <= __PADDR_MAX - len);
	UK_ASSERT(uk_pal_paddr_range_isvalid(start, len));

	/* Initialize the frame allocator and any architecture-dependent parts
	 * of the new page table
	 */
	memset(pt, 0, sizeof(struct uk_pagetable));

	rc = pgarch_pt_init(pt, start, len);
	if (unlikely(rc))
		return rc;

	/* Allocate a new top-level page table */
	rc = pg_pt_alloc(pt, &pt_vaddr, &pt_paddr, UK_PAL_PT_LEVELS - 1);
	if (unlikely(rc))
		return rc;

	rc = uk_pt_init(&pt->pt, pt_paddr);
	if (unlikely(rc)) {
		pg_pt_free(pt, pt_vaddr, UK_PAL_PT_LEVELS - 1);
		return rc;
	}

#if CONFIG_LIBUKPAGING_DIRECTMAP
	/* FIXME: The direct-mapped page table is an architecture-specific
	 * abstraction, so it should be mapped by the pgarch_ API. What
	 * currently prevents us from doing so is that upon pgarch_pt_init()
	 * we haven't yet allocated a top-level pagetable.
	 *
	 * Options:
	 * 1. Move both the allocation of the top-level page table to
	 *    pgarch_pt_init() and make it a requriement that it is
	 *    initialized by that function. Move mapping of the direct
	 *    mapped region into pgarch_pt_init(). Requires that the
	 *    pgarch layer has access to pg_pt_alloc() and pg_pt_map().
	 *
	 * 2. Create a pgarch_pt_post_init() and move mapping of the
	 *    direct-mapped region there. It also requires mapping
	 *    capabilities from pgarch.
	 */
	rc = pg_page_mapx(pt, uk_pt_vbase(&pt->pt), UK_PAL_PT_LEVELS - 1,
			  PGARCH_DIRECTMAP_AREA_START, /* vaddr */
			  0x00000000,		       /* paddr */
			  PGARCH_DIRECTMAP_AREA_SIZE,  /* len */
			  UK_PAL_PAGE_ATTR_PROT_READ |
			      UK_PAL_PAGE_ATTR_PROT_WRITE, /* attr */
			  0,				   /* flags */
			  UK_PAL_PT_Lx_PTE_INVALID(UK_PAL_PAGE_LEVEL),
			  UK_PAL_PAGE_LEVEL, NULL);
	if (unlikely(rc))
		return rc;
#endif /* CONFIG_LIBUKPAGING_DIRECTMAP */

#ifdef CONFIG_LIBUKPAGING_STATS
	/* If we have stats active, we need to discover all mappings etc. We
	 * simplify this by just cloning the page table hierarchy.
	 */
	rc = pg_pt_clone(pt, pt, 0);
	if (unlikely(rc))
		return rc;
#endif

	return 0;
}

int uk_paging_pt_add_mem(struct uk_pagetable *pt, __paddr_t start, __sz len)
{
	if (len == 0)
		return 0;

	UK_ASSERT(start <= __PADDR_MAX - len);
	UK_ASSERT(uk_pal_paddr_range_isvalid(start, len));

	return pgarch_pt_add_mem(pt, start, len);
}

int uk_paging_pt_clone(struct uk_pagetable *pt, struct uk_pagetable *pt_src,
		       unsigned long flags)
{
	UK_ASSERT(pt != pt_src);

	return pg_pt_clone(pt, pt_src, flags);
}

int uk_paging_pt_free(struct uk_pagetable *pt, unsigned long flags)
{
	int rc;

	UK_ASSERT(uk_pt_vbase(&pt->pt) != UK_PAL_VADDR_INV);
	UK_ASSERT(uk_pt_pbase(&pt->pt) != UK_PAL_PADDR_INV);

	rc = pg_page_unmap(pt, uk_pt_vbase(&pt->pt), UK_PAL_PT_LEVELS - 1,
			   UK_PAL_VADDR_INV, __SZ_MAX,
			   flags & UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	if (unlikely(rc))
		return rc;

		/* [Ticket 8921c68fee] This table is now executed by no CPU:
		 * drop any epoch-pending frames that still reference it.
		 */
#if CONFIG_HAVE_SMP
	pg_pend_release_pt(pt);
#endif /* CONFIG_HAVE_SMP */

	/* Also free the top-level page table */
	pg_pt_free(pt, uk_pt_vbase(&pt->pt), UK_PAL_PT_LEVELS - 1);

	uk_pt_term(&pt->pt);

	return 0;
}

int uk_paging_pt_walk(struct uk_pagetable *pt, __vaddr_t vaddr,
		      unsigned int *level, __vaddr_t *pt_vaddr, __pte_t *pte)
{
	return uk_pt_walk(&pt->pt, vaddr, level, pt_vaddr, pte);
}

#define PG_Lx_L0_PAGES(lvl)                                                    \
	(1UL << (UK_PAL_PAGE_Lx_SHIFT(lvl) - UK_PAL_PAGE_Lx_SHIFT(0)))

static inline int pg_falloc(struct uk_pagetable *pt, __paddr_t *paddr,
			    unsigned int level)
{
	unsigned long pages = PG_Lx_L0_PAGES(level);
	int rc;

	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	UK_ASSERT(pt->fa->falloc);

	rc = pt->fa->falloc(pt->fa, paddr, pages, FALLOC_FLAG_ALIGNED);

	return rc;
}

static inline void pg_ffree(struct uk_pagetable *pt, __paddr_t paddr,
			    unsigned int level)
{
	unsigned long pages = PG_Lx_L0_PAGES(level);
	int rc __maybe_unused;

	UK_ASSERT(level < UK_PAL_PT_LEVELS);

	UK_ASSERT(pt->fa->ffree);
	rc = pt->fa->ffree(pt->fa, paddr, pages);

	/* We expect the free to succeed or to fail with -EFAULT if
	 * the address is not in the range managed by the allocator (e.g.,
	 * mapping of the kernel code segment), or -ENOMEM if the memory has
	 * not been previously allocated or already been freed (e.g., due to
	 * a stale mapping or multiple mappings pointing to the same frame
	 * during unmap). We silently ignore all of these as the frame
	 * allocator must be able to gracefully handle these scenarios. Just
	 * capture unexpected errors with this assert.
	 */
	/* DBG: make silent frame-aliasing loud. -ENOMEM means the
	 * frame was already free: someone freed a frame twice or two
	 * mappings pointed at one frame and both got unmapped. The
	 * buddy then hands the frame to two owners later.
	 */
	if (rc != 0) {
		static unsigned long pg_ffree_bad_left = 24;

		if (pg_ffree_bad_left-- > 0)
			uk_pr_crit(
			    "paging: ffree paddr=0x%lx pages=%lu rc=%d\n",
			    (unsigned long)paddr, pages, rc);
	}
	UK_ASSERT(rc == 0 || rc == -EFAULT || rc == -ENOMEM);
}

static inline int pg_pt_alloc(struct uk_pagetable *pt, __vaddr_t *pt_vaddr,
			      __paddr_t *pt_paddr, unsigned int level)
{
	__paddr_t new_pt_paddr = UK_PAL_PADDR_INV;
	__vaddr_t new_pt_vaddr;
	unsigned int rc;

	UK_ASSERT(level < UK_PAL_PT_LEVELS);

	rc = pg_falloc(pt, &new_pt_paddr, UK_PAL_PAGE_LEVEL);
	if (unlikely(rc))
		return rc;

	new_pt_vaddr = uk_pt_frame_vaddr(new_pt_paddr);

	rc = uk_pt_table_create(new_pt_vaddr, level);
	if (unlikely(rc))
		goto EXIT_FREE;

#ifdef CONFIG_LIBUKPAGING_STATS
	pt->nr_pt_pages[level]++;
#endif /* CONFIG_LIBUKPAGING_STATS */

	*pt_vaddr = new_pt_vaddr;
	*pt_paddr = new_pt_paddr;

	return 0;

EXIT_FREE:
	/* The allocation above was always one 4K frame (level 0):
	 * free it as such. Using 'level' here released 2^(9*level)
	 * frames into the buddy freelist, corrupting it.
	 */
	pg_ffree(pt, new_pt_paddr, UK_PAL_PAGE_LEVEL);
	return -ENOMEM;
}

static inline void pg_pt_free(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			      unsigned int level)
{
	__paddr_t pt_paddr;

	UK_ASSERT(level < UK_PAL_PT_LEVELS);

	pt_paddr = uk_pt_frame_paddr(pt_vaddr);

	pg_ffree(pt, pt_paddr, UK_PAL_PAGE_LEVEL);

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(pt->nr_pt_pages[level] > 0);
	pt->nr_pt_pages[level]--;
#endif /* CONFIG_LIBUKPAGING_STATS */
}

static inline int pg_largest_level(__vaddr_t vaddr, __paddr_t paddr, __sz len,
				   unsigned int max_lvl)
{
	unsigned int lvl = max_lvl;

	while (lvl > UK_PAL_PAGE_LEVEL) {
		if (UK_PAL_PAGE_Lx_HAS(lvl) &&
		    UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl) &&
		    UK_PAL_PAGE_Lx_ALIGNED(paddr, lvl) &&
		    UK_PAL_PAGE_Lx_SIZE(lvl) <= len)
			return lvl;

		lvl--;
	}

	return lvl;
}

static int pg_page_mapx(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			unsigned int level, __vaddr_t vaddr, __paddr_t paddr,
			__sz len, unsigned long attr, unsigned long flags,
			__pte_t tmpl, unsigned int tmpl_level,
			struct uk_paging_page_mapx *mapx)
{
	unsigned int to_lvl = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	unsigned int max_lvl = pg_page_largest_level;
	unsigned int lvl = level;
	unsigned int tmp_lvl;
	__vaddr_t pt_vaddr_cache[UK_PAL_PT_LEVELS];
	__paddr_t pt_paddr;
	__pte_t pte, orig_pte;
	__sz page_size;
	unsigned int pte_idx;
	int rc, alloc_pmem;

	UK_ASSERT(len > 0);
	UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(len, to_lvl));
	UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, to_lvl));
	UK_ASSERT(uk_pal_vaddr_range_isvalid(vaddr, len));

	if (paddr != UK_PAL_PADDR_INV) {
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(paddr, to_lvl));
		UK_ASSERT(paddr <= __PADDR_MAX - len);
		UK_ASSERT(uk_pal_paddr_range_isvalid(paddr, len));

		alloc_pmem = 0;
	} else
		alloc_pmem = 1;

	if (!(flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE)) {
		if (level < max_lvl)
			max_lvl = level;

		to_lvl = pg_largest_level(vaddr, paddr, len, max_lvl);
	}

	UK_ASSERT(lvl >= to_lvl);
	pt_vaddr_cache[lvl] = pt_vaddr;

	pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
	page_size = UK_PAL_PAGE_Lx_SIZE(lvl);

	do {
		/* This loop is responsible for walking the page table down
		 * until we reach the desired level. If there is a page table
		 * missing on the way it is allocated and linked.
		 */
		while (lvl > to_lvl) {
			/* We are too high and need to walk further down */
			rc = uk_pt_pte_read_at(&pt->pt, pt_vaddr, lvl, pte_idx,
					       &pte);
			if (unlikely(rc))
				return rc;
			if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
				/* If there is already a larger page mapped
				 * at this address and we have a mapx, we
				 * split the page until we reach the target
				 * level and let the mapx decide what to do.
				 * Otherwise, we bail out.
				 */
				if (UK_PAL_PAGE_Lx_IS(pte, lvl)) {
					if (!mapx)
						return -EEXIST;

					/* [Ticket 8921c68fee] Split the
					 * existing larger mapping at its base:
					 * vaddr may sit inside it at any offset
					 * (eager huge-page mappings make this
					 * reachable: a mapping request
					 * straddling the end of a huge
					 * mapping). Same aligned-down address
					 * the unmap and set_attr paths use.
					 */
					rc = pg_page_split(
					    pt, pt_vaddr,
					    UK_PAL_PAGE_Lx_ALIGN_DOWN(vaddr,
								      lvl),
					    lvl);
					if (unlikely(rc))
						return rc;

					continue;
				}

				pt_vaddr = pg_pte_to_vaddr(pte, lvl);
			} else {
				/* There is nothing here, not even a page table.
				 * So allocate a new one and link it.
				 */
				rc = pg_pt_alloc(pt, &pt_vaddr, &pt_paddr,
						 lvl - 1);
				if (unlikely(rc))
					return rc;

				if (!(flags & UK_PAGING_PAGE_FLAG_KEEP_PTES))
					pte = tmpl;
				else
					tmpl_level = lvl;

				rc = uk_pt_table_link_at(
				    &pt->pt, pt_vaddr_cache[lvl], lvl, vaddr,
				    pt_paddr, pte, tmpl_level);
				if (unlikely(rc)) {
					pg_pt_free(pt, pt_vaddr, lvl - 1);
					return rc;
				}
			}

			UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
			lvl--;

			pt_vaddr_cache[lvl] = pt_vaddr;

			pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
			page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
		}

		UK_ASSERT(lvl == to_lvl);
		UK_ASSERT(UK_PAL_PAGE_Lx_HAS(lvl));

		/* At this point, we are at the target level and know that
		 * pages can be mapped at this level.
		 */
		rc = uk_pt_pte_read_at(&pt->pt, pt_vaddr, lvl, pte_idx, &pte);
		if (unlikely(rc))
			return rc;

		orig_pte = pte;

		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
			/* It could be that there is a page table linked at
			 * this PTE. In this case, we descent further down to
			 * the next level that allows to map pages.
			 */
			if (!UK_PAL_PAGE_Lx_IS(pte, lvl) &&
			    (!(flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE))) {
				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
				to_lvl =
				    pg_largest_level(0, 0, __SZ_MAX, lvl - 1);
				UK_ASSERT(to_lvl < lvl);

				continue;
			}

			/* This is not a page table. However, we are on the
			 * correct level. If we have a mapping function we let
			 * the mapping function decide what we should do with
			 * the existing mapping. Otherwise, bail out.
			 */
			if (!mapx)
				return -EEXIST;

			paddr = UK_PAL_PT_Lx_PTE_PADDR(pte, lvl);
		} else if (alloc_pmem) {
			UK_ASSERT(!UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl));

			paddr = UK_PAL_PADDR_INV;
			rc = pg_falloc(pt, &paddr, lvl);
			if (unlikely(rc)) {
TOO_BIG:
				/* We could not allocate a contiguous,
				 * self-aligned block of physical memory with
				 * the requested size. If we should map largest
				 * possible size, we reduce page size.
				 */
				if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) ||
				    lvl == UK_PAL_PAGE_LEVEL)
					return rc;

				/* Find lower level that allows to map pages */
				to_lvl =
				    pg_largest_level(0, 0, __SZ_MAX, lvl - 1);
				UK_ASSERT(to_lvl < lvl);

				/* Restrict following mappings */
				max_lvl = to_lvl;

				continue;
			}

			/* If something goes wrong in the following, we must
			 * free the physical memory!
			 */
		}

		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl));
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(paddr, lvl));

		if (!(flags & UK_PAGING_PAGE_FLAG_KEEP_PTES))
			pte = tmpl;
		else
			tmpl_level = lvl;

		pte = uk_pal_pte_create(paddr, attr, lvl, pte, tmpl_level);

		if (mapx) {
			/* pte will always be prepared with the PTE that we
			 * intend to write if the mapx returns success.
			 * Accessing the current PTE can be done by reading it
			 * from the page table.
			 */
			UK_ASSERT(mapx->map);
			rc = mapx->map(pt, vaddr, pt_vaddr, lvl, &pte,
				       mapx->ctx);
			if (unlikely(rc)) {
				if (alloc_pmem &&
				    !UK_PAL_PT_Lx_PTE_PRESENT(orig_pte, lvl))
					pg_ffree(pt, paddr, lvl);

				if (rc == UK_PAGING_PAGE_MAPX_ESKIP)
					goto NEXT_PTE;

				if (rc == UK_PAGING_PAGE_MAPX_ETOOBIG) {
					rc = -ENOMEM;
					goto TOO_BIG;
				}

				UK_ASSERT(rc < 0);
				return rc;
			}
		}

		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(
		    UK_PAL_PT_Lx_PTE_PADDR(pte, lvl), lvl));

		rc = uk_pt_pte_write_at(&pt->pt, pt_vaddr, lvl, pte_idx,
					UK_PAL_VADDR_INV, pte);
		if (unlikely(rc)) {
			if (alloc_pmem &&
			    !UK_PAL_PT_Lx_PTE_PRESENT(orig_pte, lvl))
				pg_ffree(pt, paddr, lvl);

			return rc;
		}

#ifdef CONFIG_LIBUKPAGING_STATS
		if (!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP))
			pt->nr_lx_pages[lvl]++;
#endif /* CONFIG_LIBUKPAGING_STATS */

		/* [Ticket 8921c68fee] Shootdown strictly AFTER the
		 * write: any remote flush triggered by it reloads the
		 * NEW mapping, so no CPU can keep (or re-cache) a
		 * translation for the replaced mapping afterwards.
		 * The old frame is owned by the caller, which frees
		 * it through the unmap path once this returns.
		 */
		if (UK_PAL_PT_Lx_PTE_PRESENT(orig_pte, lvl))
			uk_paging_tlb_shootdown(pt);

NEXT_PTE:
		UK_ASSERT(len >= page_size);
		len -= page_size;

		if (len == 0)
			break;

		UK_ASSERT(vaddr <= __VADDR_MAX - page_size);
		UK_ASSERT(paddr <= __PADDR_MAX - page_size);

		/* We need to map more pages. If we have reached the last PTE
		 * in this page table, we have to walk up again until we reach
		 * a page table where this is not the last PTE. We then walk
		 * down to the target level again.
		 */
		if (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) {
			do {
				UK_ASSERT(lvl <= level);

				/* Go up one level */
				pte_idx = UK_PAL_PT_Lx_IDX(vaddr, ++lvl);
				UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));
			} while (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1);

			pt_vaddr = pt_vaddr_cache[lvl];

			vaddr += page_size;
			paddr += page_size;

			/* When we reach the last PTE in a page table, this is
			 * always a point where the vaddr will be aligned to a
			 * larger page size, if existing. So re-evaluate the
			 * target level.
			 */
			if (!(flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE)) {
				/* The new target level must not be larger than
				 * the updated current level as we know there
				 * are page tables down to that level anyways.
				 */
				tmp_lvl = (max_lvl > lvl) ? lvl : max_lvl;
				if (alloc_pmem)
					paddr = UK_PAL_PADDR_INV;

				to_lvl = pg_largest_level(vaddr, paddr, len,
							  tmp_lvl);
				UK_ASSERT(to_lvl <= lvl);
			}

			page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
		} else {
			vaddr += page_size;
			paddr += page_size;

			if (len < page_size) {
				UK_ASSERT(
				    !(flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE));

				/* We should not map another whole page at the
				 * current level. We therefore search for the
				 * next smaller page size, that fits the
				 * remaining len. Since we know addresses are
				 * aligned at this level, we know that they
				 * will implicitly be aligned for all lower
				 * levels.
				 */
				to_lvl = pg_largest_level(0, 0, len, lvl - 1);
				UK_ASSERT(to_lvl < lvl);
			}
		}

		pte_idx++;
		UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));

	} while (1);

	return 0;
}

/*
 * Serializes page-table mutations. Concurrent demand paging is the
 * normal SMP case: APs fault on thread stacks and on the thread
 * structures the affinity migration path allocates, while the BSP pages
 * the same heap. A map mutates the table in several steps (walk, frame
 * and intermediate-table allocation, entry install); run from two CPUs
 * at once those steps split the same free block twice or install two
 * tables at one entry. The lock spans the whole mutation. Lock order:
 * ukvmem vma tree -> paging -> frame allocator (see fallocbuddy); the
 * inner paths call the frame allocator but no allocator above them.
 * Walk-only readers stay lock-free: an entry is written once, invalid
 * to valid, as a single aligned store. [Ticket f05cbd814a]
 */
static __spinlock paging_lock = UKARCH_SPINLOCK_INITIALIZER();

static unsigned long paging_lock_acquire(void)
{
	unsigned long flags = uk_lcpu_save_irqf();
#if CONFIG_LIBUKLOCKSTAT
	/* Wait is timed across the whole acquire; the SMP wait loop below
	 * sets ls_cont when it ever spins. Recorded after the lock is
	 * ours, off the release path. [Ticket afeafc9837]
	 */
	__u64 ls_t0 = uk_lockstat_tsc();
	int ls_cont = 0;
#endif
#if CONFIG_HAVE_SMP
	unsigned int i;
	unsigned int me_cpu = 0xffff;
	struct uk_lcpu *me = uk_lcpu_get_current();

	if (me) {
		for (i = 0; i < ARRAY_SIZE(pg_sd_ack); i++)
			if (pg_sd_ack[i].cpu == me) {
				pg_sd_ack[i].locking = 1;
				me_cpu = (unsigned int)pg_sd_ack[i].cpuid;
				break;
			}
	}
	{
		unsigned long wspin = 0;

		while (!ukarch_spin_trylock(&paging_lock)) {
			if (++wspin == 40000000UL) {
				pglock_stuck++;
				uk_pr_crit(
				    "paging: LOCK STUCK acq=%u rel=%u "
				    "owner[cpu=%d ra=0x%lx tid=%p %.15s]\n",
				    (unsigned int)pglock_acq,
				    (unsigned int)pglock_rel,
				    (int)pglock_owner_cpu,
				    (unsigned long)pglock_owner_ra,
				    pglock_owner_tid, pglock_owner_name + 1);
				UK_BUG();
			}
#if CONFIG_LIBUKLOCKSTAT
			ls_cont = 1;
#endif
			__asm__ __volatile__("pause");
		}
	}
	pglock_acq++;
	pglock_acq_cpu = me_cpu;
	{
		struct uk_thread *ct = uk_thread_current();

		pglock_owner_cpu = me_cpu;
		pglock_owner_ra = (__u64)(uintptr_t)__builtin_return_address(0);
		pglock_owner_tid = ct;
		pglock_owner_name[0] = '?';
		pglock_owner_name[1] = 0;
		if (ct && ct->name) {
			unsigned int j;

			for (j = 0;
			     j < sizeof(pglock_owner_name) - 1 && ct->name[j];
			     j++)
				pglock_owner_name[j + 1] = ct->name[j];
			pglock_owner_name[j + 1] = 0;
		}
	}
	pglock_t0 = ukplat_monotonic_clock();
	pglock_held = 1;
	/* [Ticket 8921c68fee] We may be walking or writing page tables
	 * and the caller may immediately act on translations through
	 * this CPU's TLB: drop stale entries first if any CPU
	 * invalidated mappings since our last paging op. Clear the
	 * waiter flag only after acknowledging: from here on every
	 * translation this CPU uses is fresh.
	 */
	uk_paging_tlb_self_fence();
	if (me) {
		for (i = 0; i < ARRAY_SIZE(pg_sd_ack); i++)
			if (pg_sd_ack[i].cpu == me) {
				pg_sd_ack[i].locking = 0;
				break;
			}
	}
#else  /* !CONFIG_HAVE_SMP */
	ukarch_spin_lock(&paging_lock);
	uk_paging_tlb_self_fence();
#endif /* CONFIG_HAVE_SMP */
#if CONFIG_LIBUKLOCKSTAT
	uk_lockstat_add(UK_LS_PAGING,
			uk_lockstat_delta(ls_t0, uk_lockstat_tsc()), ls_cont);
#endif
	return flags;
}

static void paging_lock_release(unsigned long flags)
{
#if CONFIG_HAVE_SMP
	pglock_rel++;
	pglock_owner_cpu = 0xffff;
	pglock_owner_name[0] = 0;
	{
		struct uk_lcpu *me = uk_lcpu_get_current();
		unsigned int j;

		pglock_rel_cpu = 0xffff;
		if (me)
			for (j = 0; j < ARRAY_SIZE(pg_sd_ack); j++)
				if (pg_sd_ack[j].cpu == me) {
					pglock_rel_cpu =
					    (unsigned int)pg_sd_ack[j].cpuid;
					break;
				}
	}
	pglock_held = 0;
	pglock_held_ns = ukplat_monotonic_clock() - pglock_t0;
#endif /* CONFIG_HAVE_SMP */
	ukarch_spin_unlock(&paging_lock);
	uk_lcpu_restore_irqf(flags);
}

/* [Ticket 8921c68fee] Fault-under-paging-lock rescue.
 *
 * paging_lock is non-recursive and every lazy-mapped page fault needs
 * it for the mapx fixup. If the fault is taken while this CPU already
 * holds the lock (e.g. stack-growth push inside a paging operation),
 * waiting for the lock deadlocks the whole kernel: this is the exact
 * mechanism behind the silent SMP packet stall of ticket 8921c68fee -
 * a JVM thread stack push in the SD-sync wait hit an unmapped page
 * while the thread's own acquire held paging_lock.
 *
 * Rescue: additive page-table population needs no shootdown and no
 * cross-CPU coordination - it only links new table pages and fills
 * invalid leaves, so it cannot invalidate any translation any CPU
 * holds. Run it inline under the already-held lock. Anything that is
 * not purely additive (present leaf / attribute change) is refused
 * with EEXIST, exactly as the normal path would when unmapping is
 * involved.
 */
static volatile unsigned long pg_nested_mapx;

static int pglock_held_by_self(void)
{
#if CONFIG_HAVE_SMP
	struct uk_lcpu *me = uk_lcpu_get_current();
	unsigned int i;

	if (!pglock_held)
		return 0;
	for (i = 0; i < ARRAY_SIZE(pg_sd_ack); i++)
		if (pg_sd_ack[i].cpu == me)
			return pglock_owner_cpu ==
			       (unsigned int)pg_sd_ack[i].cpuid;
#endif /* CONFIG_HAVE_SMP */
	return 0;
}

/* Public entries: the map lock around the mutation bodies. */
int uk_paging_page_mapx(struct uk_pagetable *pt, __vaddr_t vaddr,
			__paddr_t paddr, unsigned long pages,
			unsigned long attr, unsigned long flags,
			struct uk_paging_page_mapx *mapx)
{
	unsigned long irqf;
	int rc;

	if (unlikely(pglock_held_by_self())) {
		/* Fault taken while this CPU holds paging_lock:
		 * perform the additive walk inline (see above).
		 */
		pg_nested_mapx++;
		return uk_paging_page_mapx_inner(pt, vaddr, paddr, pages, attr,
						 flags, mapx);
	}

	irqf = paging_lock_acquire();
	rc = uk_paging_page_mapx_inner(pt, vaddr, paddr, pages, attr, flags,
				       mapx);
	paging_lock_release(irqf);
	return rc;
}

int uk_paging_page_unmap(struct uk_pagetable *pt, __vaddr_t vaddr,
			 unsigned long pages, unsigned long flags)
{
	unsigned long irqf;
	int rc;

	irqf = paging_lock_acquire();
	rc = uk_paging_page_unmap_inner(pt, vaddr, pages, flags);
	paging_lock_release(irqf);
	return rc;
}

int uk_paging_page_set_attr(struct uk_pagetable *pt, __vaddr_t vaddr,
			    unsigned long pages, unsigned long new_attr,
			    unsigned long flags)
{
	unsigned long irqf;
	int rc;

	irqf = paging_lock_acquire();
	rc = uk_paging_page_set_attr_inner(pt, vaddr, pages, new_attr, flags);
	paging_lock_release(irqf);
	return rc;
}

static int uk_paging_page_mapx_inner(struct uk_pagetable *pt, __vaddr_t vaddr,
				     __paddr_t paddr, unsigned long pages,
				     unsigned long attr, unsigned long flags,
				     struct uk_paging_page_mapx *mapx)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len;

	if (unlikely(pages == 0))
		return 0;

	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	if (unlikely(!UK_PAL_PAGE_Lx_HAS(level)))
		return -EOPNOTSUPP;
	UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

	len = pages * UK_PAL_PAGE_Lx_SIZE(level);

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP));
#endif /* CONFIG_LIBUKPAGING_STATS */

	UK_ASSERT(uk_pt_vbase(&pt->pt) != UK_PAL_VADDR_INV);
	UK_ASSERT(uk_pt_pbase(&pt->pt) != UK_PAL_PADDR_INV);

	UK_ASSERT(vaddr <= __VADDR_MAX - len);

	return pg_page_mapx(pt, uk_pt_vbase(&pt->pt), UK_PAL_PT_LEVELS - 1,
			    vaddr, paddr, len, attr, flags,
			    UK_PAL_PT_Lx_PTE_INVALID(UK_PAL_PAGE_LEVEL),
			    UK_PAL_PAGE_LEVEL, mapx);
}

static int pg_page_split(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			 __vaddr_t vaddr, unsigned int level)
{
	unsigned int to_lvl __maybe_unused = level - 1;
	__vaddr_t new_pt_vaddr;
	__paddr_t new_pt_paddr;
	int rc;

	UK_ASSERT(level > UK_PAL_PAGE_LEVEL);
	UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
	UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, level));

	/* Create a page table that will hold all mappings and potential
	 * child tables.
	 */
	rc = pg_pt_alloc(pt, &new_pt_vaddr, &new_pt_paddr, level - 1);
	if (unlikely(rc))
		return rc;

	/* Replace the page with mappings of the next smaller page size that
	 * map the same contiguous range of physical memory
	 */
	rc = uk_pt_table_split_at(&pt->pt, pt_vaddr, level, vaddr, new_pt_vaddr,
				  new_pt_paddr);
	if (unlikely(rc)) {
		pg_pt_free(pt, new_pt_vaddr, level - 1);
		return rc;
	}

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(pt->nr_lx_pages[level] > 0);
	pt->nr_lx_pages[level]--;
	pt->nr_lx_pages[to_lvl] +=
	    UK_PAL_PAGE_Lx_SIZE(level) / UK_PAL_PAGE_Lx_SIZE(to_lvl);
	pt->nr_lx_splits[level]++;
#endif /* CONFIG_LIBUKPAGING_STATS */

	return 0;
}

/* [Ticket 8921c68fee] Frames returned to the frame allocator are
 * recycled immediately. Until every CPU's TLB (including cached
 * intermediate page-table entries) has dropped the translations, a
 * remote CPU can still write through the stale leaf entry - or walk
 * through a stale intermediate entry into a freed table frame that
 * the buddy already reused as a page table or data page for
 * somebody else. That is the silent cross-CPU corruption this fixes.
 * Unmap therefore batches its frees and shoots down once per batch
 * before releasing any frame.
 */
struct pg_free_item {
	__paddr_t paddr;
	__vaddr_t v;
	unsigned int lvl;
	int is_pt;
};

struct pg_pend_block {
	struct pg_pend_block *next;
	struct uk_pagetable *pt;
	__u64 gen;
	unsigned int n;
	struct pg_free_item items[256];
};

#define PG_PEND_POOL 512

static struct pg_pend_block pg_pend_pool[PG_PEND_POOL] __maybe_unused;
static struct pg_pend_block *pg_pend_head __maybe_unused;
static struct pg_pend_block *pg_pend_free __maybe_unused;
static __spinlock pg_pend_lock __maybe_unused = UKARCH_SPINLOCK_INITIALIZER();
static unsigned long pg_pend_forced __maybe_unused;
/* Index of the next never-handed-out pool block; claimed with a
 * bump allocator, list push below is per-block under the lock.
 */
static volatile unsigned int pg_pend_next_init __maybe_unused;
static unsigned long pg_pend_inact_logged __maybe_unused;

static void pg_pend_free_items(struct uk_pagetable *pt,
			       struct pg_free_item *items, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		if (items[i].is_pt)
			pg_pt_free(pt, items[i].v, items[i].lvl);
		else
			pg_ffree(pt, items[i].paddr, items[i].lvl);
}

#if CONFIG_HAVE_SMP
/* Lowest acknowledged generation over all registered CPUs. Only ever
 * called with IRQs masked; scan is over per-CPU rows whose .acked is
 * written solely by its owner after that owner flushed its TLB.
 */
static __u64 pg_pend_min_ack(void)
{
	__u64 min = ~(__u64)0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pg_sd_ack); i++) {
		if (!pg_sd_ack[i].cpu || pg_sd_ack[i].locking ||
		    pg_sd_ack[i].halted)
			continue;
		if (pg_sd_ack[i].acked < min)
			min = pg_sd_ack[i].acked;
	}
	return min;
}

/* [Ticket 8921c68fee] Block until every non-exempt CPU has fenced
 * generation g (IPI delivered or safe point reached). Required before
 * a PRESENT PTE is torn down or redirected: after this point no CPU
 * holds a translation for the old value, so stores issued after the
 * change cannot land in the old frame and loads cannot observe it.
 * Exemptions match the allocator gate: halted CPUs fence on wake
 * before any user execution; CPUs waiting for the paging lock fence
 * right after acquisition. Fails loudly on timeout.
 */

static unsigned long __maybe_unused pg_pend_leaked_dbg(void)
{
	return pg_pend_forced;
}

static __attribute__((noinline)) void pg_sd_sync_timeout(__u64 g __unused)
{
	{
		static unsigned long pg_sd_sync_to;

		pg_sd_sync_to++;
	}
}

static void __maybe_unused pg_sd_sync(__u64 g)
{
	unsigned long spins;
	unsigned int ti;
	__snsec t0;

	if (g == 0)
		return;
	ti = pgsd_tr_n % PGSD_TR;
	t0 = ukplat_monotonic_clock();
	pgsd_tr[ti].g = g;
	pgsd_tr[ti].t0 = t0;
	pgsd_tr[ti].t1 = 0;
	pgsd_tr[ti].done = 0;
	pgsd_tr_n++;
	for (spins = 0; spins < 2000000UL; spins++) {
		/* STRICT: every CPU must have passed g, and
		 * min_ack must have moved past g (not merely equal
		 * via an uninitialized/infinite row).
		 */
		if (pg_pend_min_ack() >= g) {
			pgsd_tr[ti].t1 = ukplat_monotonic_clock();
			pgsd_tr[ti].min_ack = pg_pend_min_ack();
			pgsd_tr[ti].done = 1;
			return;
		}
#if CONFIG_ARCH_X86_64
		__asm__ __volatile__("pause");
#endif
	}
	pg_sd_sync_timeout(g);
}

/* Invalidate the whole active table and wait for every CPU to pass
 * the new epoch. Currently unused: every caller that once pre-synced
 * (unmap, remap, set_attr) proved that syncing BEFORE the PTE write
 * opens the reload window - kept for future callers that need a
 * strict barrier with no subsequent write to race against.
 */
static void __maybe_unused pg_sd_sync_pt(struct uk_pagetable *pt)
{
#if CONFIG_HAVE_SMP
	pg_sd_sync(uk_paging_tlb_shootdown(pt));
#endif
}

/* Release pending frame batches whose epoch every CPU has passed.
 * A frame is only recycled once no CPU can hold a translation for its
 * old mapping anymore: not even CPUs deep inside a long syscall, which
 * is precisely the window that IPI shootdown and immediate free both
 * leave open. Safe points (thread switch, syscall entry, paging-lock
 * acquisition) drain this list, so pending depth is bounded by the
 * length of one in-flight operation.
 */
static void pg_pend_try_release(void)
{
	struct pg_pend_block **pp, *b;
	unsigned long irqf;
	__u64 min;

	if (!pg_pend_head)
		return;

	irqf = uk_lcpu_save_irqf();
	ukarch_spin_lock(&pg_pend_lock);
	min = pg_pend_min_ack();

	pp = &pg_pend_head;
	while ((b = *pp) != NULL) {
		if (b->gen > min) {
			pp = &b->next;
			continue;
		}
		*pp = b->next;
		pg_pend_free_items(b->pt, b->items, b->n);
		b->n = 0;
		b->next = pg_pend_free;
		pg_pend_free = b;
	}
	ukarch_spin_unlock(&pg_pend_lock);
	uk_lcpu_restore_irqf(irqf);
}

/* Force-release everything pending for a page table that is being
 * torn down: an inactive table is executed by no CPU, so its epochs
 * cannot gate anything anymore. Prevents dangling pt pointers.
 */
static void pg_pend_release_pt(struct uk_pagetable *pt)
{
	struct pg_pend_block **pp, *b;
	unsigned long irqf;

	if (!pg_pend_head)
		return;

	irqf = uk_lcpu_save_irqf();
	ukarch_spin_lock(&pg_pend_lock);
	pp = &pg_pend_head;
	while ((b = *pp) != NULL) {
		if (b->pt != pt) {
			pp = &b->next;
			continue;
		}
		*pp = b->next;
		pg_pend_free_items(b->pt, b->items, b->n);
		b->n = 0;
		b->next = pg_pend_free;
		pg_pend_free = b;
	}
	ukarch_spin_unlock(&pg_pend_lock);
	uk_lcpu_restore_irqf(irqf);
}

static void pg_unmap_drain(struct uk_pagetable *pt, struct pg_free_item *fl,
			   unsigned int *n)
{
	struct pg_pend_block *b;
	unsigned long irqf, spins;
	__u64 g;

	if (*n == 0)
		return;

	g = uk_paging_tlb_shootdown(pt);

	if (g == 0) {
		/* Inactive page table: nobody executes it. */
		if (pg_pend_inact_logged++ < 8)
			uk_pr_crit(
			    "paging: unmap on INACTIVE pt=%p (n=%u gen=%llu)\n",
			    (void *)pt, *n, (unsigned long long)pg_sd_gen);
		pg_pend_free_items(pt, fl, *n);
		*n = 0;
		return;
	}

	/* Lazily chain the static pool: no init hook runs before the
	 * first unmap, and an empty free list here made every non-fast
	 * drain fall straight into forced immediate release (the
	 * variant O..P2 "queue" never actually queued anything).
	 */
	if (unlikely(pg_pend_next_init < PG_PEND_POOL)) {
		unsigned int idx;

		for (;;) {
			idx = (unsigned int)__sync_fetch_and_add(
			    &pg_pend_next_init, 1);
			if (idx >= PG_PEND_POOL)
				break;
			b = &pg_pend_pool[idx];
			b->n = 0;

			irqf = uk_lcpu_save_irqf();
			ukarch_spin_lock(&pg_pend_lock);
			b->next = pg_pend_free;
			pg_pend_free = b;
			ukarch_spin_unlock(&pg_pend_lock);
			uk_lcpu_restore_irqf(irqf);
		}
	}

	/* Releasable older epochs must come back to the pool on THIS
	 * CPU: the other CPUs may all be halted or lock-waiting (the
	 * two gate exemptions), and then no fence of theirs ever runs
	 * try_release - the drain CPU is the only one that can refill
	 * the pool. Skipping this starved the pool at full
	 * acknowledgment and forced immediate release (variant-P
	 * dump: all rows acked == gen, pool empty).
	 */
	if (pg_pend_head)
		pg_pend_try_release();

	/* Fast path: every CPU has already passed this epoch (idle
	 * CPUs fence in a tight loop, so this usually holds): any walk
	 * after the PTE clears misses, and any entry made before them
	 * was dropped by the flush that accompanied each acknowledgment.
	 * Recycle immediately.
	 */
	if (pg_pend_min_ack() >= g) {
		pg_pend_free_items(pt, fl, *n);
		*n = 0;
		return;
	}

	/* Somebody is behind. Give it a bounded moment to reach a safe
	 * point before queueing: a long unmap loop must not outrun the
	 * pool depth of the acking CPUs.
	 */
	for (spins = 0; spins < 50000UL; spins++) {
		if (pg_pend_min_ack() >= g)
			break;
		if ((spins & 0xff) == 0 && pg_pend_head)
			pg_pend_try_release();
#if CONFIG_ARCH_X86_64
		__asm__ __volatile__("pause");
#endif
	}
	if (pg_pend_min_ack() >= g) {
		pg_pend_free_items(pt, fl, *n);
		*n = 0;
		return;
	}

	/* Last refill before queueing: releasable epochs may have
	 * appeared while the ack check ran. */
	if (pg_pend_head)
		pg_pend_try_release();

	irqf = uk_lcpu_save_irqf();
	ukarch_spin_lock(&pg_pend_lock);
	b = pg_pend_free;
	if (b) {
		pg_pend_free = b->next;
		ukarch_spin_unlock(&pg_pend_lock);
		uk_lcpu_restore_irqf(irqf);

		b->pt = pt;
		b->gen = g;
		b->n = *n;
		memcpy(b->items, fl, *n * sizeof(*fl));
		*n = 0;

		irqf = uk_lcpu_save_irqf();
		ukarch_spin_lock(&pg_pend_lock);
		b->next = pg_pend_head;
		pg_pend_head = b;
		ukarch_spin_unlock(&pg_pend_lock);
		uk_lcpu_restore_irqf(irqf);

		pg_pend_try_release();
		return;
	}

	/* Pool exhausted: an operation longer than every safe-point
	 * drain window. Fall back to immediate release (loudly once);
	 * the stale window degenerates to the pre-fix behavior.
	 */
	if (pg_pend_forced++ < 5) {
		unsigned int i;

		uk_pr_crit("paging: pending-pool exhausted (forced=%lu "
			   "gen=%llu): freed without epoch wait\n",
			   pg_pend_forced, (unsigned long long)pg_sd_gen);
		for (i = 0; i < ARRAY_SIZE(pg_sd_ack); i++)
			uk_pr_crit(
			    "  row%u cpu=%p acked=%llu locking=%d state=%d\n",
			    i, (void *)pg_sd_ack[i].cpu,
			    (unsigned long long)pg_sd_ack[i].acked,
			    pg_sd_ack[i].locking,
			    pg_sd_ack[i].cpu ? pg_sd_ack[i].cpu->state : -1);
	}
	ukarch_spin_unlock(&pg_pend_lock);
	uk_lcpu_restore_irqf(irqf);
	pg_pend_free_items(pt, fl, *n);
	*n = 0;
}
#else  /* !CONFIG_HAVE_SMP */
static void __maybe_unused pg_pend_try_release(void) {}

static void pg_unmap_drain(struct uk_pagetable *pt, struct pg_free_item *fl,
			   unsigned int *n)
{
	if (*n == 0)
		return;
	uk_paging_tlb_shootdown(pt);
	pg_pend_free_items(pt, fl, *n);
	*n = 0;
}
#endif /* CONFIG_HAVE_SMP */

static int pg_page_unmap(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			 unsigned int level, __vaddr_t vaddr, __sz len,
			 unsigned long flags)
{
	unsigned int to_lvl = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	unsigned int plvl, lvl = level;

	/* [Ticket 8921c68fee] Do NOT shootdown/sync here: a sync that
	 * lands BEFORE the PTEs are cleared opens a fatal window - a
	 * remote CPU acknowledges the epoch, resumes running, and
	 * lazily re-caches this still-present mapping before the
	 * clearer reaches this PTE; the epoch gate then sees it acked
	 * and recycles the frame under its live TLB entry (the boot
	 * buddy-corruption class: stale write into a reused frame).
	 * Correct ordering is clear-first: pg_unmap_drain() below
	 * shoots down only AFTER every PTE of the batch is cleared,
	 * so no flush-then-reload can ever resurrect a dead mapping,
	 * and release waits for those post-clear acks.
	 */
	__vaddr_t pt_vaddr_cache[UK_PAL_PT_LEVELS];
	__pte_t pte, new_pte;
	__sz page_size;
	unsigned int pte_idx_cache[UK_PAL_PT_LEVELS];
	unsigned int first_pte_idx[UK_PAL_PT_LEVELS];
	unsigned int pte_idx, i;
	int rc, skip_pt_free;
	struct pg_free_item freelist[256];
	unsigned int nfree = 0;

	UK_ASSERT(lvl >= to_lvl);
	pt_vaddr_cache[lvl] = pt_vaddr;

	if (vaddr == UK_PAL_VADDR_INV) {
		UK_ASSERT(len == __SZ_MAX);

		pte_idx = 0;
		page_size = 0;
	} else {
		UK_ASSERT(len > 0);
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(len, to_lvl));
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, to_lvl));
		UK_ASSERT(vaddr <= __VADDR_MAX - len);
		UK_ASSERT(uk_pal_vaddr_range_isvalid(vaddr, len));

		pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
		page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
	}

	first_pte_idx[lvl] = pte_idx;
	skip_pt_free = (flags & UK_PAGING_PAGE_FLAG_KEEP_PTES);

	do {
		rc = uk_pt_pte_read_at(&pt->pt, pt_vaddr, lvl, pte_idx, &pte);
		if (unlikely(rc))
			return rc;

		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {

			/* There is a page table at this PTE.
			 * Descent, if allowed.
			 */
			if (!UK_PAL_PAGE_Lx_IS(pte, lvl)) {
				if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) &&
				    lvl == to_lvl)
					return -EFAULT;

				pt_vaddr = pg_pte_to_vaddr(pte, lvl);

				pte_idx_cache[lvl] = pte_idx;

				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
				lvl--;

				pt_vaddr_cache[lvl] = pt_vaddr;

				if (vaddr == UK_PAL_VADDR_INV) {
					pte_idx = 0;
					UK_ASSERT(page_size == 0);
				} else {
					pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
					page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
				}

				first_pte_idx[lvl] = pte_idx;
				skip_pt_free =
				    (flags & UK_PAGING_PAGE_FLAG_KEEP_PTES);

				continue;
			}

			UK_ASSERT(UK_PAL_PAGE_Lx_IS(pte, lvl));

			/* At this point, we know that there is a page mapped
			 * here. If we do not enforce a certain page size we
			 * might have to split the page (i.e., it is larger
			 * than the remaining len to unmap, or it is not
			 * aligned to the current vaddr).
			 */
			if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) &&
			    lvl != to_lvl)
				return -EFAULT;

			if ((page_size > len) ||
			    (!UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl))) {
				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);

				rc = pg_page_split(
				    pt, pt_vaddr,
				    UK_PAL_PAGE_Lx_ALIGN_DOWN(vaddr, lvl), lvl);
				if (unlikely(rc))
					return rc;

				continue;
			}

			UK_ASSERT(len >= page_size);
			UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl));

			/* At this point, we know that we can safely invalidate
			 * the current PTE as it is a page with a size that
			 * is below the remaining len to unmap and the address
			 * we want to unmap is aligned to the page size.
			 */
			new_pte = (flags & UK_PAGING_PAGE_FLAG_KEEP_PTES)
				      ? UK_PAL_PT_Lx_PTE_CLEAR_PRESENT(pte, lvl)
				      : UK_PAL_PT_Lx_PTE_INVALID(lvl);

			rc = uk_pt_pte_write_at(&pt->pt, pt_vaddr, lvl, pte_idx,
						vaddr, new_pte);
			if (unlikely(rc))
				return rc;

#ifdef CONFIG_LIBUKPAGING_STATS
			if (!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP)) {
				UK_ASSERT(pt->nr_lx_pages[lvl] > 0);
				pt->nr_lx_pages[lvl]--;
			}
#endif /* CONFIG_LIBUKPAGING_STATS */

			if (!(flags & UK_PAGING_PAGE_FLAG_KEEP_FRAMES)) {
				freelist[nfree].paddr =
				    UK_PAL_PT_Lx_PTE_PADDR(pte, lvl);
				freelist[nfree].is_pt = 0;
				freelist[nfree].lvl = lvl;
				nfree++;
				if (nfree == ARRAY_SIZE(freelist))
					pg_unmap_drain(pt, freelist, &nfree);
			}
		}

		/* Compute how many bytes of the requested range this PTE
		 * covers. When skipping a non-present higher-level PTE from an
		 * unaligned vaddr, advancing by full page_size would jump past
		 * the start of the next PTE (or terminate early via
		 * len <= page_size) and leave subsequent pages mapped.
		 */
		__sz step = (vaddr == UK_PAL_VADDR_INV)
				? 0
				: (page_size - (vaddr & (page_size - 1)));

		/* If this is not the last PTE and there are still pages to
		 * unmap, we continue to the next PTE in this level
		 */
		if ((pte_idx < UK_PAL_PT_Lx_PTES(lvl) - 1) && len > step) {
			UK_ASSERT(vaddr <= __VADDR_MAX - step);
			vaddr += step;
			len -= step;
			pte_idx++;

			continue;
		}

		UK_ASSERT((pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) ||
			  (len <= step));

		/* At this point, we either invalidated the last PTE in this
		 * page table and we have to walk up again, or we tried to
		 * invalidate the last page in the mapping (i.e.,
		 * len <= step). Note that if len < step there was no
		 * mapping for the remaining range and the mapping would have
		 * been on a lower level. In all cases, we can free page
		 * tables on the way up if the caller did not request to keep
		 * the PTEs and all other PTEs are INVALID.
		 */
		while ((pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) ||
		       ((len <= step) && !skip_pt_free)) {

			/* If we reached the top level, stop. */
			if (lvl == level)
				break;

			/* Save PTE index and level in case we try to free
			 * the PT
			 */
			i = pte_idx;
			plvl = lvl;

			/* Go up one level */
			pte_idx = pte_idx_cache[++lvl];
			UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));

			if (skip_pt_free)
				continue;

			/* Check if the PTEs we did not touch are all invalid.
			 * In that case we can free the page table. We start
			 * with the entries following the unmapped range and
			 * continue with the entries preceding the range. If
			 * we find a non-zero PTE, we know the page table is
			 * still in use and we cannot free it. This means we
			 * cannot remove any of the upper page table levels.
			 * Note that we always have to include the PTE that
			 * we started with in the level, because when we run
			 * this while loop multiple times and go up each level
			 * we might not freed the lower-level page table. So it
			 * is not guaranteed that the "current" PTE is always
			 * invalid.
			 */
			while (i++ < UK_PAL_PT_Lx_PTES(plvl) - 1) {
				rc = uk_pt_pte_read_at(&pt->pt, pt_vaddr, plvl,
						       i, &pte);
				if (unlikely(rc))
					return rc;

				if (pte != UK_PAL_PT_Lx_PTE_INVALID(plvl)) {
					skip_pt_free = 1;
					break;
				}
			}

			if (skip_pt_free)
				continue;

			i = first_pte_idx[plvl];
			do {
				rc = uk_pt_pte_read_at(&pt->pt, pt_vaddr, plvl,
						       i, &pte);
				if (unlikely(rc))
					return rc;

				if (pte != UK_PAL_PT_Lx_PTE_INVALID(plvl)) {
					skip_pt_free = 1;
					break;
				}
			} while (i-- > 0);

			if (skip_pt_free)
				continue;

			pt_vaddr = pt_vaddr_cache[lvl];
			/* At this point, we know that the page table does not
			 * contain any valid entries and we can safely free it
			 */
			rc = uk_pt_pte_write_at(&pt->pt, pt_vaddr, lvl, pte_idx,
						vaddr,
						UK_PAL_PT_Lx_PTE_INVALID(lvl));
			if (unlikely(rc))
				return rc;

			freelist[nfree].v = pt_vaddr_cache[plvl];
			freelist[nfree].is_pt = 1;
			freelist[nfree].lvl = plvl;
			nfree++;
			if (nfree == ARRAY_SIZE(freelist))
				pg_unmap_drain(pt, freelist, &nfree);
		}

		if (len <= step)
			break;

		pt_vaddr = pt_vaddr_cache[lvl];

		UK_ASSERT(vaddr <= __VADDR_MAX - step);
		vaddr += step;
		len -= step;

		if (vaddr != UK_PAL_VADDR_INV)
			page_size = UK_PAL_PAGE_Lx_SIZE(lvl);

		/* Do not move this into the while condition. We use continue */
		if (++pte_idx == UK_PAL_PT_Lx_PTES(lvl))
			break;

	} while (1);

	pg_unmap_drain(pt, freelist, &nfree);

	if (vaddr == UK_PAL_VADDR_INV && uk_pt_isactive(&pt->pt))
		uk_paging_tlb_shootdown(pt);

	return 0;
}

static int uk_paging_page_unmap_inner(struct uk_pagetable *pt, __vaddr_t vaddr,
				      unsigned long pages, unsigned long flags)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len = __SZ_MAX;

	if (unlikely(pages == 0))
		return 0;

	if (vaddr != UK_PAL_VADDR_INV) {
		/* Ensure that the length does not overflow */
		UK_ASSERT(level < UK_PAL_PT_LEVELS);
		UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
		UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

		len = pages * UK_PAL_PAGE_Lx_SIZE(level);
	}

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP));
#endif /* CONFIG_LIBUKPAGING_STATS */

	UK_ASSERT(uk_pt_vbase(&pt->pt) != UK_PAL_VADDR_INV);
	UK_ASSERT(uk_pt_pbase(&pt->pt) != UK_PAL_PADDR_INV);

	return pg_page_unmap(pt, uk_pt_vbase(&pt->pt), UK_PAL_PT_LEVELS - 1,
			     vaddr, len, flags);
}

static int pg_page_set_attr(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			    unsigned int level, __vaddr_t vaddr, __sz len,
			    unsigned long new_attr, unsigned long flags)
{
	unsigned int to_lvl = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	unsigned int lvl = level;

	__vaddr_t pt_vaddr_cache[UK_PAL_PT_LEVELS];
	__pte_t pte;
	__sz page_size;
	unsigned int pte_idx_cache[UK_PAL_PT_LEVELS];
	unsigned int pte_idx;
	int rc;

	UK_ASSERT(lvl >= to_lvl);
	pt_vaddr_cache[lvl] = pt_vaddr;

	if (vaddr == UK_PAL_VADDR_INV) {
		UK_ASSERT(len == __SZ_MAX);

		pte_idx = 0;
		page_size = 0;
	} else {
		UK_ASSERT(len > 0);
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(len, to_lvl));
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, to_lvl));
		UK_ASSERT(vaddr <= __VADDR_MAX - len);
		UK_ASSERT(uk_pal_vaddr_range_isvalid(vaddr, len));

		pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
		page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
	}

	do {
		rc = uk_pt_pte_read_at(&pt->pt, pt_vaddr, lvl, pte_idx, &pte);
		if (unlikely(rc))
			return rc;

		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
			/* Check if there is a page table at this PTE. In that
			 * case descent, if allowed.
			 */
			if (!UK_PAL_PAGE_Lx_IS(pte, lvl)) {
				if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) &&
				    lvl == to_lvl)
					return -EFAULT;

				pt_vaddr = pg_pte_to_vaddr(pte, lvl);

				pte_idx_cache[lvl] = pte_idx;

				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
				lvl--;

				pt_vaddr_cache[lvl] = pt_vaddr;

				if (vaddr == UK_PAL_VADDR_INV) {
					pte_idx = 0;
					UK_ASSERT(page_size == 0);
				} else {
					pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
					page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
				}

				continue;
			}

			UK_ASSERT(UK_PAL_PAGE_Lx_IS(pte, lvl));

			/* At this point, we know that there is a page mapped
			 * here. If we do not enforce a certain page size we
			 * might have to split the page (i.e., it is larger
			 * than the remaining len to change, or it is not
			 * aligned to the current vaddr).
			 */
			if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) &&
			    lvl != to_lvl)
				return -EFAULT;

			if ((page_size > len) ||
			    (!UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl))) {
				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);

				rc = pg_page_split(
				    pt, pt_vaddr,
				    UK_PAL_PAGE_Lx_ALIGN_DOWN(vaddr, lvl), lvl);
				if (unlikely(rc))
					return rc;

				continue;
			}

			UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl));

			/* At this point, we know that we can safely change the
			 * current PTE as it is a page with a size that is
			 * below the remaining len to change and the address we
			 * want to change is aligned to the page size.
			 */
			rc = uk_pt_set_attr_at(&pt->pt, pt_vaddr, lvl, vaddr,
					       new_attr);
			if (unlikely(rc))
				return rc;
		}

		__sz step = (vaddr == UK_PAL_VADDR_INV)
				? 0
				: (page_size - (vaddr & (page_size - 1)));

		/* Bail out if there is nothing more to do */
		if (step >= len)
			break;

		len -= step;

		UK_ASSERT(vaddr <= __VADDR_MAX - step);
		vaddr += step;

		/* We need to change more pages. If we have reached the last PTE
		 * in this page table, we have to walk up again until we reach
		 * a page table where this is not the last PTE.
		 */
		if (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) {
			do {
				/* If we reached the top level, stop. */
				if (lvl == level)
					break;

				/* Go up one level */
				pte_idx = pte_idx_cache[++lvl];
				UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));
			} while (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1);

			pt_vaddr = pt_vaddr_cache[lvl];

			if (vaddr != UK_PAL_VADDR_INV)
				page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
		}

		/* Do not move this into the while condition. We use continue */
		if (++pte_idx == UK_PAL_PT_Lx_PTES(lvl))
			break;

	} while (1);

	/* [Ticket 8921c68fee] Shootdown strictly AFTER the attribute
	 * writes, never before: the old pre-write sync let a remote CPU
	 * acknowledge the epoch, resume, and re-cache the OLD-attribute
	 * entry through the still-unwritten PTE, leaving it writable
	 * across the PROT_NONE transition the JVM GC traps rely on.
	 * After the write, any flush reloads the NEW attributes.
	 */
	if (uk_pt_isactive(&pt->pt))
		uk_paging_tlb_shootdown(pt);

	return 0;
}

static int uk_paging_page_set_attr_inner(struct uk_pagetable *pt,
					 __vaddr_t vaddr, unsigned long pages,
					 unsigned long new_attr,
					 unsigned long flags)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len = __SZ_MAX;

	if (unlikely(pages == 0))
		return 0;

	if (vaddr != UK_PAL_VADDR_INV) {
		/* Ensure that the length does not overflow */
		UK_ASSERT(level < UK_PAL_PT_LEVELS);
		UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
		UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

		len = pages * UK_PAL_PAGE_Lx_SIZE(level);
	}

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP));
#endif /* CONFIG_LIBUKPAGING_STATS */

	UK_ASSERT(uk_pt_vbase(&pt->pt) != UK_PAL_VADDR_INV);
	UK_ASSERT(uk_pt_pbase(&pt->pt) != UK_PAL_PADDR_INV);

	return pg_page_set_attr(pt, uk_pt_vbase(&pt->pt), UK_PAL_PT_LEVELS - 1,
				vaddr, len, new_attr, flags);
}

__paddr_t uk_paging_virt_to_phys(__vaddr_t address)
{
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	__vaddr_t vaddr = (__vaddr_t)address;
	__pte_t pte;
	unsigned int level = UK_PAGING_PAGE_LEVEL;
	unsigned long offset;
	int rc __maybe_unused;

	rc = uk_paging_pt_walk(pt, UK_PAGING_PAGE_ALIGN_DOWN(vaddr), &level,
			       __NULL, &pte);
	UK_ASSERT(rc == 0);

	UK_ASSERT(UK_PAGING_PT_Lx_PTE_PRESENT(pte, level));
	UK_ASSERT(UK_PAGING_PAGE_Lx_IS(pte, level));

	offset = vaddr - UK_PAGING_PAGE_Lx_ALIGN_DOWN(vaddr, level);

	return UK_PAGING_PT_Lx_PTE_PADDR(pte, level) + offset;
}

__vaddr_t uk_paging_page_kmap(struct uk_pagetable *pt, __paddr_t paddr,
			      unsigned long pages, unsigned long flags)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len = __SZ_MAX;

	UK_ASSERT(pages > 0);
	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
	UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

	len = pages * UK_PAL_PAGE_Lx_SIZE(level);

	return pgarch_kmap(pt, paddr, len);
}

void uk_paging_page_kunmap(struct uk_pagetable *pt, __vaddr_t vaddr,
			   unsigned long pages, unsigned long flags)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len = __SZ_MAX;

	UK_ASSERT(pages > 0);
	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
	UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

	len = pages * UK_PAL_PAGE_Lx_SIZE(level);

	pgarch_kunmap(pt, vaddr, len);
}

static inline unsigned long bootinfo_to_page_attr(__u16 flags)
{
	unsigned long prot = 0;

	if (flags & UKPLAT_MEMRF_READ)
		prot |= UK_PAL_PAGE_ATTR_PROT_READ;
	if (flags & UKPLAT_MEMRF_WRITE)
		prot |= UK_PAL_PAGE_ATTR_PROT_WRITE;
	if (flags & UKPLAT_MEMRF_EXECUTE)
		prot |= UK_PAL_PAGE_ATTR_PROT_EXEC;

	return prot;
}

int uk_paging_init(void)
{
	struct ukplat_memregion_desc *mrd;
	unsigned long prot;
	int rc;

#if CONFIG_ARCH_X86_64 && CONFIG_PLAT_KVM && CONFIG_HAVE_SMP &&                \
    !CONFIG_LIBUKPAGING_DIRECTMAP
	/* libukpt reaches page-table frames through the direct-map alias. */
	uk_pr_err("ukpaging: x86_64 KVM SMP requires the direct map to access "
		  "page-table frames\n");
	return -EOPNOTSUPP;
#endif

	/* Initialize the frame allocator with the free physical memory
	 * regions supplied via the boot info. The new page table uses the
	 * one currently active.
	 */
	rc = -ENOMEM; /* In case there is no region */
	ukplat_memregion_foreach(&mrd, UKPLAT_MEMRT_FREE, 0, 0)
	{
		UK_ASSERT_VALID_FREE_MRD(mrd);

		/* Not mapped */
		mrd->vbase = __U64_MAX;
		mrd->flags &= ~UKPLAT_MEMRF_PERMS;

		if (!kernel_pt.fa) {
			rc =
			    uk_paging_pt_init(&kernel_pt, mrd->pbase,
					      mrd->pg_count * UK_PAL_PAGE_SIZE);
			if (unlikely(rc))
				kernel_pt.fa = NULL;
		} else {
			rc = uk_paging_pt_add_mem(&kernel_pt, mrd->pbase,
						  mrd->pg_count *
						      UK_PAL_PAGE_SIZE);
		}

		/* We do not fail if we cannot add this memory region to the
		 * frame allocator. If the range is too small to hold the
		 * metadata, this is expected. Just ignore this error.
		 */
		if (unlikely(rc && rc != -ENOMEM))
			uk_pr_err("Cannot add %12lx-%12lx to paging: %d\n",
				  mrd->pbase, mrd->pbase + mrd->len, rc);
	}

	/* The frame allocator should've only had page-aligned memory regions
	 * added to it. Make sure nothing happened in the meantime.
	 */
	UK_ASSERT(!(kernel_pt.fa->free_memory & ~UK_PAL_PAGE_MASK));

	if (unlikely(!kernel_pt.fa))
		return rc;

	/* Perform mappings */
	ukplat_memregion_foreach(&mrd, 0, 0, 0)
	{
		/* Free mem is managed by falloc */
		if (mrd->type == UKPLAT_MEMRT_FREE)
			continue;

		UK_ASSERT_VALID_MRD(mrd);

		prot = bootinfo_to_page_attr(mrd->flags);

		rc = uk_paging_page_map(&kernel_pt, mrd->vbase, mrd->pbase,
					mrd->pg_count, prot, 0);
		if (unlikely(rc))
			return rc;
	}

	/* Activate page table */
	rc = uk_paging_pt_set_active(&kernel_pt);
	if (unlikely(rc))
		return rc;

	return 0;
}
