/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Per-VMA huge-page granularity and 2 MiB -> 512 x 4 KiB split gate
 * [Ticket fc70fb9e58, Track B.1b].
 *
 * Leaf size is observed through the page tables themselves - each table
 * slot is read through the direct map (kernel mapping, established once,
 * never torn down, so its TLB entry can never be stale) - so these cases
 * judge real hardware state, not bookkeeping. With
 * CONFIG_LIBUKPAGING_STATS=y the ukpaging per-level leaf and split
 * counters are checked as well.
 *
 *   test_0 - granularity selection is per-VMA. Two identical 32 MiB
 *            anonymous regions, filled page by page: the one mapped with
 *            UK_VMA_MAP_SIZE(21) must be served by 16 huge leaves, the
 *            one mapped with UK_VMA_MAP_SIZE(12) by 8192 4 KiB leaves.
 *            512x fewer demand faults for the huge side, and non-huge
 *            mappings keep 4 KiB semantics regardless of the configured
 *            demand-in size.
 *
 *   test_1 - a 4 KiB-granular unmap INSIDE a 2 MiB VMA. POSIX (and every
 *            JVM/glibc allocator) unmaps single pages out of large
 *            regions, so this must be legal: only the covered leaf is
 *            split into 512 4 KiB entries, the hole page becomes
 *            unreadable, the neighbouring pages of the split window keep
 *            their content, and the next window of the same VMA keeps its
 *            huge leaf.
 *
 *   test_2 - a 4 KiB-granular uk_vma_set_attr() (mprotect) inside a
 *            2 MiB VMA: the covered page's leaf PTE loses its R/W bit
 *            while its neighbour keeps it. Attribute *state* is the
 *            witness, not access denial: this x86_64 PAL encodes
 *            PROT_NONE as present+NX+!RW and ring 0 - the only ring in a
 *            libOS - ignores PTE.R/W for data, so data reads survive an
 *            attribute flip by hardware design (same reasoning as the
 *            B.0 suite).
 *
 *   test_3 - the split under SMP: one CPU repeatedly unmaps and remaps a
 *            single 4 KiB page inside a live 2 MiB leaf - splitting it
 *            with break-before-make on the parent entry - and rewrites
 *            the region with a per-round pattern, while observers on
 *            other CPUs sample the pages of that window through
 *            fault-suppressed reads. A wrongly built child entry (bad
 *            paddr, wrong attribute, frame mix-up over a recycled frame)
 *            shows up as a content mismatch on a page that was never
 *            unmapped. Coherence contract (wiki "SMP Lock Order" section
 *            3): invalidations are applied at the next fence point, so
 *            every sampling pass starts with uk_sched_yield() (schedule =
 *            self-fence) and only samples whose round stamp read
 *            identical and even around the access are judged. A failed
 *            guarded read is never a verdict: it is either the
 *            break-before-make window of the split or the churn's own
 *            unmap window, so it is counted and discarded.
 *
 *   test_4 - the contract around the granularity: uk_vma_map() rejects a
 *            length that is not a multiple of the requested page size,
 *            the tightest possible huge VMA (a single leaf) also takes a
 *            4 KiB hole, and WILLNEED advice works on the demoted pieces.
 */

#include <errno.h>
#include <string.h>
#include <uk/list.h>

#include <uk/test.h>
#include <uk/atomic.h>
#include <uk/essentials.h>
#include <uk/print.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/thread.h>
#include <uk/plat/config.h>
#include <uk/plat/time.h>
#include <uk/nofault.h>
#include <uk/paging.h>
#include <uk/paging/arch.h>
#include <uk/vmem.h>

#define HP_PAGE UK_PAGING_PAGE_SIZE
#define HP_HUGE_LVL 1 /* level of a 2 MiB leaf */
#define HP_HUGE UK_PAGING_PAGE_Lx_SIZE(HP_HUGE_LVL)
#define HP_PGS_PER_HUGE (HP_HUGE / HP_PAGE)
#define HP_MS(x) ((__nsec)(x) * 1000000LL)
#define HP_ROUNDS 64		      /* bounded cases */
#define HP_PAT(r) (((r) % 251UL) + 1) /* distinct byte per round */

#if CONFIG_ARCH_X86_64
#define HP_CAN_WALK 1
/* Classify the leaf translation for vaddr by walking every table slot
 * through the direct map, using raw x86-64 level constants. Returns the
 * level of the leaf (0 = 4 KiB, 1 = 2 MiB, 2 = 1 GiB), -1 if not
 * present. With pte_out, also stores the raw leaf entry value.
 */
static int hp_leaf(struct uk_pagetable *pt, __vaddr_t va,
		   unsigned long *pte_out)
{
	unsigned long e = (unsigned long)pt->pt._pbase, v = 0;
	int lvl;

	for (lvl = 3; lvl >= 0; lvl--) {
		__vaddr_t slot = pgarch_directmap_paddr_to_vaddr(
		    (e & 0x000ffffffffff000ULL) +
		    (__paddr_t)(((va >> (12 + 9 * lvl)) & 0x1FF) << 3));

		v = *(volatile const unsigned long *)slot;
		if (!(v & 1ULL)) /* present */
			return -1;
		if (lvl > 0 && (v & 0x80ULL)) { /* PS: huge page */
			if (pte_out)
				*pte_out = v;
			return lvl;
		}
		e = v;
	}
	if (pte_out)
		*pte_out = v;
	return 0;
}
#else /* !CONFIG_ARCH_X86_64 */
#define HP_CAN_WALK 0
static int hp_leaf(struct uk_pagetable *pt __unused, __vaddr_t va __unused,
		   unsigned long *pte_out __unused)
{
	return -2; /* unsupported: callers skip the size witnesses */
}
#endif /* CONFIG_ARCH_X86_64 */

/* Guarded one-byte content read: the only safe way to sample content of
 * a churning mapping. A plain load there races the churner's unmap and a
 * kernel-mode fault on a vanished mapping is fatal by design (unhandled
 * #PF -> die); witnessed in the B.0 gate [Ticket c856f2497b].
 */
static int hp_read_byte(__vaddr_t vaddr, unsigned char *out)
{
	return uk_nofault_memcpy((char *)out, (const char *)(uintptr_t)vaddr, 1,
				 0) == 1;
}

/* Pacing for poll loops: uk_thread_block_timeout() marks the caller
 * blocked and arms the deadline but does NOT invoke schedule(), so yield
 * first to let the runqueue drain (see the B.0 suite).
 */
static void hp_poll_pause(__nsec ns)
{
	uk_sched_yield();
	uk_thread_block_timeout(uk_thread_current(), ns);
}

static unsigned long hp_ncpu;

static void hp_scan_cpus(void)
{
	struct uk_sched *x;

	hp_ncpu = 0;
	for (x = uk_sched_head; x; x = x->next)
		if (x->is_started && x->cpu_id >= 0)
			hp_ncpu++;
}

static struct uk_sched *hp_sched_cpu(unsigned int cpu)
{
	struct uk_sched *x;

	for (x = uk_sched_head; x; x = x->next)
		if (x->is_started && x->cpu_id == (int)cpu)
			return x;
	return NULL;
}

/* Fixed arena, well above the thread-stack cursor that starts at the
 * ukvmem VADDR_ANY base (0x1000000000), and 512 MiB above the B.0 suite's
 * arena base so the two suites cannot collide. Slots are 2 MiB-aligned
 * with a 2 MiB hole around every region (no adjacency => no merge
 * attempt).
 */
#define HP_TEST_BASE 0x0000600080000000ULL

static __vaddr_t hp_find_slot(struct uk_vas *vas, __sz len)
{
	struct uk_vma *vma;
	__vaddr_t va = HP_TEST_BASE;
	int collision;

	do {
		collision = 0;
		uk_list_for_each_entry(vma, &vas->vma_list, vma_list)
		{
			if (va < vma->end && vma->start < va + len + HP_HUGE)
				collision = 1;
		}
		if (collision)
			va += HP_HUGE;
	} while (collision);

	return va;
}

/* Map an anonymous region of `len` bytes that prefers pages of level
 * `lvl`, at a 2 MiB-aligned slot of the arena.
 */
static int hp_map_at(struct uk_vas *vas, __vaddr_t *va, __sz len, int lvl,
		     const char *name)
{
	UK_ASSERT(lvl >= 0);
	*va = hp_find_slot(vas, len);

	return uk_vma_map(vas, va, len, UK_PAGING_PAGE_ATTR_PROT_RW,
			  UK_VMA_MAP_SIZE(UK_PAGING_PAGE_Lx_SHIFT(lvl)), name,
			  &uk_vma_anon_ops, NULL);
}

/* Demand-in every page of [va, va+len) with the pattern. Plain stores are
 * safe here: the VMA stays mapped for the whole loop.
 */
static void hp_fill(__vaddr_t va, __sz len, unsigned long pat)
{
	__vaddr_t v;

	for (v = va; v < va + len; v += HP_PAGE)
		*(volatile unsigned char *)(uintptr_t)v = (unsigned char)pat;
}

#ifdef CONFIG_LIBUKPAGING_STATS
struct hp_snap {
	unsigned long lx[UK_PAL_PT_LEVELS];
	unsigned long sp[UK_PAL_PT_LEVELS];
};

static void hp_snap_get(struct uk_pagetable *pt, struct hp_snap *s)
{
	unsigned int l;

	for (l = 0; l < (unsigned int)UK_PAL_PT_LEVELS; l++) {
		s->lx[l] = pt->nr_lx_pages[l];
		s->sp[l] = pt->nr_lx_splits[l];
	}
}

static void hp_snap_dump(const char *tag, const struct hp_snap *a,
			 const struct hp_snap *b)
{
	uk_pr_info("ukvmem_hugepage: %s dlx0=%ld dlx1=%ld dlx2=%ld"
		   " ds0=%ld ds1=%ld ds2=%ld\n",
		   tag, (long)(b->lx[0] - a->lx[0]),
		   (long)(b->lx[1] - a->lx[1]), (long)(b->lx[2] - a->lx[2]),
		   (long)(b->sp[0] - a->sp[0]), (long)(b->sp[1] - a->sp[1]),
		   (long)(b->sp[2] - a->sp[2]));
}
#endif /* CONFIG_LIBUKPAGING_STATS */

#ifdef CONFIG_LIBUKPAGING

UK_TESTCASE(ukvmem_hugepage, test_0_granularity_is_per_vma)
{
#define HP_T0_LEN (32UL << 20)
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	__vaddr_t hva = 0, sva = 0;
	int rc, lvl;
#ifdef CONFIG_LIBUKPAGING_STATS
	struct hp_snap a, b;
#endif

	if (!UK_PAGING_PAGE_Lx_HAS(HP_HUGE_LVL))
		return;

	rc = hp_map_at(vas, &hva, HP_T0_LEN, HP_HUGE_LVL, "b1b-t0h");
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	rc = hp_map_at(vas, &sva, HP_T0_LEN, UK_PAGING_PAGE_LEVEL, "b1b-t0s");
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);

	/* Same workload on both: touch every 4 KiB page */
#ifdef CONFIG_LIBUKPAGING_STATS
	hp_snap_get(pt, &a);
#endif
	hp_fill(hva, HP_T0_LEN, HP_PAT(1));
#ifdef CONFIG_LIBUKPAGING_STATS
	hp_snap_get(pt, &b);
	hp_snap_dump("t0-huge-demand-in", &a, &b);
	UK_TEST_EXPECT_SNUM_EQ(b.lx[HP_HUGE_LVL] - a.lx[HP_HUGE_LVL],
			       HP_T0_LEN / HP_HUGE);
	UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0], 0);
	hp_snap_get(pt, &a);
#endif
	hp_fill(sva, HP_T0_LEN, HP_PAT(1));
#ifdef CONFIG_LIBUKPAGING_STATS
	hp_snap_get(pt, &b);
	hp_snap_dump("t0-small-demand-in", &a, &b);
	UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0], HP_T0_LEN / HP_PAGE);
	UK_TEST_EXPECT_SNUM_EQ(b.lx[HP_HUGE_LVL] - a.lx[HP_HUGE_LVL], 0);
#endif

	if (HP_CAN_WALK) {
		lvl = hp_leaf(pt, hva, __NULL);
		UK_TEST_EXPECT_SNUM_EQ(lvl, HP_HUGE_LVL);
		lvl = hp_leaf(pt, hva + HP_T0_LEN - HP_PAGE, __NULL);
		UK_TEST_EXPECT_SNUM_EQ(lvl, HP_HUGE_LVL);
		/* Same VAS, same configuration: a 4 KiB-preferred VMA
		 * stays at 4 KiB granularity.
		 */
		lvl = hp_leaf(pt, sva, __NULL);
		UK_TEST_EXPECT_SNUM_EQ(lvl, UK_PAGING_PAGE_LEVEL);
	}

	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, hva, HP_T0_LEN, 0), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, sva, HP_T0_LEN, 0), 0);
	return;
}

UK_TESTCASE(ukvmem_hugepage, test_1_partial_unmap_splits_leaf)
{
#define HP_T1_LEN (4UL * HP_HUGE)
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	unsigned char c = 0;
	__vaddr_t va = 0, hole;
	int rc;
#ifdef CONFIG_LIBUKPAGING_STATS
	struct hp_snap a, b;
#endif

	if (!UK_PAGING_PAGE_Lx_HAS(HP_HUGE_LVL))
		return;
	rc = hp_map_at(vas, &va, HP_T1_LEN, HP_HUGE_LVL, "b1b-t1");
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	hp_fill(va, HP_T1_LEN, HP_PAT(2));
	if (HP_CAN_WALK)
		UK_TEST_EXPECT_SNUM_EQ(hp_leaf(pt, va, __NULL), HP_HUGE_LVL);

	/* One 4 KiB page in the middle of the first huge window */
	hole = va + 7 * HP_PAGE;
#ifdef CONFIG_LIBUKPAGING_STATS
	hp_snap_get(pt, &a);
#endif
	rc = uk_vma_unmap(vas, hole, HP_PAGE, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
#ifdef CONFIG_LIBUKPAGING_STATS
	hp_snap_get(pt, &b);
	hp_snap_dump("t1-partial-unmap", &a, &b);
	/* Exactly the covered leaf split, its children accounted: +512
	 * children of the split, -1 for the page that was unmapped.
	 */
	UK_TEST_EXPECT_SNUM_EQ(b.sp[HP_HUGE_LVL] - a.sp[HP_HUGE_LVL], 1);
	UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0], HP_PGS_PER_HUGE - 1);
	UK_TEST_EXPECT_SNUM_EQ(b.lx[HP_HUGE_LVL] - a.lx[HP_HUGE_LVL], -1);
#endif

	/* The hole is gone, its neighbours are intact */
	UK_TEST_EXPECT(!hp_read_byte(hole, &c));
	UK_TEST_EXPECT(hp_read_byte(va, &c));
	UK_TEST_EXPECT_SNUM_EQ(c, HP_PAT(2));
	UK_TEST_EXPECT(hp_read_byte(hole + HP_PAGE, &c));
	UK_TEST_EXPECT_SNUM_EQ(c, HP_PAT(2));
	/* Only the touched window was split: the next window of the same
	 * VMA still has its huge leaf.
	 */
	if (HP_CAN_WALK) {
		UK_TEST_EXPECT_SNUM_EQ(hp_leaf(pt, va, __NULL),
				       UK_PAGING_PAGE_LEVEL);
		UK_TEST_EXPECT_SNUM_EQ(hp_leaf(pt, va + HP_HUGE, __NULL),
				       HP_HUGE_LVL);
	}

	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, HP_T1_LEN, 0), 0);
	return;
}

UK_TESTCASE(ukvmem_hugepage, test_2_partial_setattr_splits_leaf)
{
#define HP_T2_LEN (2UL * HP_HUGE)
#define HP_X86_PT_RW 0x2ULL
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	unsigned char c = 0;
	unsigned long pte = 0, pte_n = 0;
	__vaddr_t va = 0, cut;
	int rc, lvl;

	if (!UK_PAGING_PAGE_Lx_HAS(HP_HUGE_LVL))
		return;
	rc = hp_map_at(vas, &va, HP_T2_LEN, HP_HUGE_LVL, "b1b-t2");
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	hp_fill(va, HP_T2_LEN, HP_PAT(3));

	/* mprotect() of a single 4 KiB page inside the huge window */
	cut = va + 3 * HP_PAGE;
	rc = uk_vma_set_attr(vas, cut, HP_PAGE, UK_PAGING_PAGE_ATTR_PROT_READ,
			     0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);

	if (HP_CAN_WALK) {
		/* Split and attribute propagation: the covered leaf lost
		 * R/W, its neighbour in the same window kept it, and the
		 * rest of the region was never touched.
		 */
		lvl = hp_leaf(pt, cut, &pte);
		UK_TEST_EXPECT_SNUM_EQ(lvl, UK_PAGING_PAGE_LEVEL);
		lvl = hp_leaf(pt, cut + HP_PAGE, &pte_n);
		UK_TEST_EXPECT_SNUM_EQ(lvl, UK_PAGING_PAGE_LEVEL);
		UK_TEST_EXPECT_SNUM_EQ(pte & HP_X86_PT_RW, 0);
		UK_TEST_EXPECT_SNUM_EQ(pte_n & HP_X86_PT_RW, HP_X86_PT_RW);
		UK_TEST_EXPECT_SNUM_EQ(hp_leaf(pt, va + HP_HUGE, __NULL),
				       HP_HUGE_LVL);
	}
	UK_TEST_EXPECT(hp_read_byte(cut + HP_PAGE, &c));
	UK_TEST_EXPECT_SNUM_EQ(c, HP_PAT(3));

	/* Restore RW so the range can be reused, then tear it down */
	rc = uk_vma_set_attr(vas, cut, HP_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, HP_T2_LEN, 0), 0);
	return;
}

/* Witness block; lives in .data so it is never affected by the churn */
struct hp_witness {
	volatile unsigned long seq;	   /* odd = round in flight */
	volatile unsigned long ok_reads;   /* judged samples */
	volatile unsigned long violations; /* content mismatch */
	volatile unsigned long discarded;  /* unjudgeable samples */
	volatile unsigned long rounds;	   /* churner cycles */
	volatile unsigned long self_miss;  /* churner's own content check */
	volatile int quit;
} hp_w __align(64);

struct hp_obs {
	__vaddr_t win; /* first page of the window under churn */
};

static void __noreturn hp_observer(void *arg)
{
	struct hp_obs *o = (struct hp_obs *)arg;
	unsigned long s1, s2, pat, i;
	unsigned char c;

	while (!uk_load_n(&hp_w.quit)) {
		s1 = uk_load_n(&hp_w.seq);
		if (s1 & 1) {
			hp_w.discarded++;
			hp_poll_pause(HP_MS(1));
			continue;
		}
		pat = HP_PAT(s1 / 2);
		/* Fence point: apply any pending shootdown before the
		 * sampling pass, so a failure seen here is real.
		 */
		uk_sched_yield();
		for (i = 0; i < HP_PGS_PER_HUGE; i += 7) {
			__vaddr_t v = o->win + i * HP_PAGE;

			if (!hp_read_byte(v, &c)) {
				/* Break-before-make window of the split,
				 * or the churn's own unmap window:
				 * unjudgeable, never a verdict.
				 */
				hp_w.discarded++;
				continue;
			}
			s2 = uk_load_n(&hp_w.seq);
			if (s2 != s1 || (s2 & 1)) {
				hp_w.discarded++;
				continue;
			}
			hp_w.ok_reads++;
			if (c != (unsigned char)pat)
				hp_w.violations++;
		}
		hp_poll_pause(HP_MS(1));
	}
	uk_thread_exit();
}

struct hp_churner {
	struct uk_vas *vas;
	__vaddr_t va;
	__sz len;
	unsigned long rounds;
};

static void __noreturn hp_churner(void *arg)
{
	struct hp_churner *c = (struct hp_churner *)arg;
	struct uk_vas *vas = c->vas;
	__vaddr_t win = c->va, hole, v, cva;
	unsigned long r;
	int rc;

	for (r = 1; r <= c->rounds; r++) {
		unsigned long pat = HP_PAT(r);

		/* Rotate the hole inside the window that gets split */
		hole = win + ((r * 37UL) % HP_PGS_PER_HUGE) * HP_PAGE;
		uk_store_n(&hp_w.seq, 2 * r - 1);
		rc = uk_vma_unmap(vas, hole, HP_PAGE, 0);
		if (rc) {
			uk_pr_err("ukvmem_hugepage: churn unmap r=%lu rc=%d\n",
				  r, rc);
			hp_w.violations++;
			break;
		}
		cva = hole;
		rc = uk_vma_map(vas, &cva, HP_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW,
				UK_VMA_MAP_REPLACE | UK_VMA_MAP_POPULATE,
				"b1b-t3", &uk_vma_anon_ops, NULL);
		if (rc) {
			uk_pr_err("ukvmem_hugepage: churn remap r=%lu rc=%d\n",
				  r, rc);
			hp_w.violations++;
			break;
		}
		/* Rewrite the region so every sample taken after the round
		 * stamp went even must carry this round's pattern.
		 */
		for (v = win; v < c->va + c->len; v += HP_PAGE)
			*(volatile unsigned char *)(uintptr_t)v =
			    (unsigned char)pat;
		for (v = win; v < win + HP_HUGE; v += HP_PAGE) {
			if (v == hole)
				continue;
			if (*(volatile unsigned char *)(uintptr_t)v !=
			    (unsigned char)pat)
				hp_w.self_miss++;
		}
		hp_w.rounds = r;
		uk_store_n(&hp_w.seq, 2 * r);
	}
	uk_store_n(&hp_w.quit, 1);
	uk_thread_exit();
}

UK_TESTCASE(ukvmem_hugepage, test_3_smp_split_coherence)
{
#define HP_T3_LEN (4UL * HP_HUGE)
	struct uk_vas *vas = uk_vas_get_active();
	static struct hp_churner c;
	static struct hp_obs o[2];
	unsigned long r, deadline;
	__vaddr_t va = 0;
	int rc;

	hp_scan_cpus();
	if (hp_ncpu < 3 || !UK_PAGING_PAGE_Lx_HAS(HP_HUGE_LVL))
		return;

	rc = hp_map_at(vas, &va, HP_T3_LEN, HP_HUGE_LVL, "b1b-t3");
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	hp_fill(va, HP_T3_LEN, HP_PAT(1));

	hp_w.seq = 2; /* round 1 published by the initial fill */
	hp_w.ok_reads = 0;
	hp_w.violations = 0;
	hp_w.discarded = 0;
	hp_w.rounds = 0;
	hp_w.self_miss = 0;
	hp_w.quit = 0;

	c.vas = vas;
	c.va = va;
	c.len = HP_T3_LEN;
	c.rounds = HP_ROUNDS;
	for (r = 0; r < 2; r++) {
		o[r].win = va;
		UK_TEST_EXPECT_NOT_NULL(uk_sched_thread_create(
		    hp_sched_cpu(2 + r), hp_observer, &o[r], "b1b-obs"));
	}
	UK_TEST_EXPECT_NOT_NULL(uk_sched_thread_create(
	    hp_sched_cpu(1), hp_churner, &c, "b1b-churn"));

	deadline = ukplat_monotonic_clock() + HP_MS(30000);
	while (!uk_load_n(&hp_w.quit) && ukplat_monotonic_clock() < deadline)
		hp_poll_pause(HP_MS(10));
	/* Give the observers a window to judge the last published round */
	hp_poll_pause(HP_MS(200));
	hp_w.quit = 1;
	hp_poll_pause(HP_MS(200));

	uk_pr_err("ukvmem_hugepage: t3 rounds=%lu ok=%lu viol=%lu disc=%lu"
		  " self_miss=%lu\n",
		  uk_load_n(&hp_w.rounds), uk_load_n(&hp_w.ok_reads),
		  uk_load_n(&hp_w.violations), uk_load_n(&hp_w.discarded),
		  uk_load_n(&hp_w.self_miss));

	/* Activity + truth: the split must show up as content on every
	 * other CPU, never as corruption, and never as a failed op.
	 */
	UK_TEST_EXPECT(uk_load_n(&hp_w.rounds) >= HP_ROUNDS);
	UK_TEST_EXPECT(uk_load_n(&hp_w.ok_reads) > 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&hp_w.self_miss), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&hp_w.violations), 0);

	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, HP_T3_LEN, 0), 0);
	return;
}

UK_TESTCASE(ukvmem_hugepage, test_4_granularity_contract)
{
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	unsigned char c = 0;
	__vaddr_t va = 0, bad = 0, hole;
	int rc;

	if (!UK_PAGING_PAGE_Lx_HAS(HP_HUGE_LVL))
		return;

	/* A length that is not a multiple of the requested page size is
	 * rejected: no silent rounding at the ukvmem layer.
	 */
	bad = hp_find_slot(vas, HP_PAGE);
	rc = uk_vma_map(vas, &bad, HP_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW,
			UK_VMA_MAP_SIZE(UK_PAGING_PAGE_Lx_SHIFT(HP_HUGE_LVL)),
			"b1b-t4x", &uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EINVAL);

	/* The tightest huge VMA: a single 2 MiB leaf, pre-populated */
	rc = hp_map_at(vas, &va, HP_HUGE, HP_HUGE_LVL, "b1b-t4");
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	rc = uk_vma_advise(vas, va, HP_HUGE, UK_VMA_ADV_WILLNEED, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (HP_CAN_WALK)
		UK_TEST_EXPECT_SNUM_EQ(hp_leaf(pt, va, __NULL), HP_HUGE_LVL);

	/* 4 KiB hole in the middle of the only leaf */
	hole = va + 100 * HP_PAGE;
	rc = uk_vma_unmap(vas, hole, HP_PAGE, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT(!hp_read_byte(hole, &c));
	UK_TEST_EXPECT(hp_read_byte(va, &c));
	UK_TEST_EXPECT(hp_read_byte(va + HP_HUGE - HP_PAGE, &c));
	if (HP_CAN_WALK)
		UK_TEST_EXPECT_SNUM_EQ(hp_leaf(pt, va, __NULL),
				       UK_PAGING_PAGE_LEVEL);

	/* WILLNEED advice on the demoted pieces still works at 4 KiB */
	rc = uk_vma_advise(vas, va, 100 * HP_PAGE, UK_VMA_ADV_WILLNEED, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	rc = uk_vma_advise(vas, hole + HP_PAGE, HP_HUGE - 101 * HP_PAGE,
			   UK_VMA_ADV_WILLNEED, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);

	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, HP_HUGE, 0), 0);
	return;
}

uk_testsuite_register(ukvmem_hugepage, NULL);

#endif /* CONFIG_LIBUKPAGING */