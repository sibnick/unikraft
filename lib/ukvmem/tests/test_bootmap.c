/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Boot-mapping gate for the paging layer the SMP lineage relies on before
 * anything is mapped by demand [Ticket 739334deac, Track B.1a].
 *
 * The lineage made two boot-time mapping changes, both performance
 * relevant and both invisible from the outside:
 *
 *   - the direct map is created with the largest page size the physical
 *     layout allows (1 GiB leaves on x86-64) instead of 4 KiB everywhere;
 *   - ukboot pre-maps half of the free memory for the kernel heap with the
 *     largest page size and caps the heap allocator to it, instead of
 *     mapping 16 pages and letting the heap grow through faults. The second
 *     one is a correctness requirement for SMP, not only a speed-up: a
 *     first touch of new heap memory faults, and if that happens inside the
 *     frame allocator's leaf critical section the fault handler waits for
 *     the VAS lock while the remote VAS critical section waits for the
 *     allocator lock - a circular wait.
 *
 * Nothing checked either property, so either can silently regress to 4 KiB
 * and the only symptom is a slower, racy kernel. Like test_vmem_hugepage.c,
 * these cases judge the page tables themselves: every table slot is read
 * through the direct map (a kernel mapping that is established once and
 * never torn down, so its TLB entry cannot be stale), so what is asserted
 * is hardware state, not bookkeeping. With CONFIG_LIBUKPAGING_STATS=y the
 * ukpaging per-level leaf counters back the walk.
 *
 *   test_0 - the heap VMA is eagerly backed with large leaves. Walks the
 *            "heap" VMA in largest-page steps and measures: the leading run
 *            of present windows (that run IS the eager pre-mapping), the
 *            leaf level of each of them, and what an allocation burst from
 *            the capped heap does to the leaf counters. The burst must not
 *            change any counter at any level. That is the ticket's "zero
 *            heap demand faults" in the only form that can be observed -
 *            ukpaging counts leaves, not faults. The tail above the eager
 *            run is reported, not asserted: it is unmapped on purpose, its
 *            frames belong to the frame allocator, and the capped heap
 *            cannot reach it.
 *
 *   test_1 - the direct map covers all of RAM with large leaves. Walks the
 *            direct map in largest-page steps over memory. Every sampled
 *            frame must be present - that is what makes
 *            uk_paging_directmap_paddr_to_vaddr(), the walkers here and DMA
 *            usable - and the bulk of the leaves must be of the largest
 *            level: a window that a physical hole, the kernel image or the
 *            page tables themselves split is legitimately smaller. It also
 *            checks that memory fits in the direct-map area, since the
 *            mapping is a single offset window (PGARCH_DIRECTMAP_AREA_SIZE)
 *            and RAM above it cannot be direct-mapped at all.
 *
 *   test_2 - CONFIG_LIBUKVMEM_DEMAND_PAGE_IN_SIZE, the global page-in
 *            granularity for VMAs that carry no per-VMA preference, does
 *            what it says and nothing more. A large anonymous VMA with
 *            largest-page aligned bounds is filled page by page and the leaf
 *            mix must match the configured level - note that the value is
 *            turned into a level by UK_PAGING_PAGE_SHIFT_Lx(), so on x86-64
 *            only 12 and 21 select anything: anything between them is a
 *            4 KiB demand-in wearing a large-page number. Then the same size
 *            region is touched sparsely, once per largest-page window, which
 *            is where a large granularity costs memory instead of saving it:
 *            every touch backs its whole window. Fill time, leaf counts and
 *            the frames spent are printed for whichever setting is built, so
 *            the default is a measured choice rather than a guess. A per-VMA
 *            UK_VMA_MAP_SIZE preference outranks the knob either way
 *            (test_vmem_hugepage.c test_0).
 *
 *   test_3 - the heap allocator's address domain is mapped in full. bbuddy
 *            only ever hands out addresses inside the domain it was
 *            initialized with, and ukboot initializes it with exactly the
 *            eagerly mapped run [Ticket 8921c68fee]. Those two numbers must
 *            never drift apart or malloc returns unmapped memory whose
 *            first touch faults inside the allocator's IRQ-off section.
 *            test_0 walks the heap VMA, which is larger than both; this
 *            case asks the allocator itself for its domain and walks that,
 *            so it fails on the drift, not just on a smaller eager run.
 *            [Ticket 178]
 *
 * The cases run against the ACTIVE address space and only read kernel
 * state; test_2 maps and unmaps a region of its own.
 */

#include <errno.h>
#include <string.h>

#include <uk/test.h>
#include <uk/alloc.h>
#include <uk/essentials.h>
#include <uk/falloc.h>
#include <uk/list.h>
#include <uk/print.h>
#include <uk/plat/config.h>
#include <uk/plat/time.h>
#ifdef CONFIG_LIBUKBOOT_INITBBUDDY
#include <uk/allocbbuddy.h> /* [Ticket 178] heap domain introspection */
#endif
#include <uk/paging.h>
#include <uk/paging/arch.h>
#include <uk/vmem.h>

#ifdef CONFIG_LIBUKPAGING

#define BM_PAGE UK_PAGING_PAGE_SIZE
#define BM_HUGE_LVL 1 /* level of a 2 MiB leaf */
#define BM_HUGE UK_PAGING_PAGE_Lx_SIZE(BM_HUGE_LVL)
#define BM_MIB (1UL << 20)

/* Highest page level this build can use for a leaf (2 where 1 GiB pages
 * exist, 1 where only 2 MiB leaves do, 0 where there are no large pages)
 */
static inline int bm_top_level(void)
{
	int lvl;

	for (lvl = UK_PAL_PT_LEVELS - 1; lvl > 0; lvl--)
		if (UK_PAGING_PAGE_Lx_HAS(lvl))
			return lvl;
	return 0;
}

#if CONFIG_ARCH_X86_64
#define BM_CAN_WALK 1
/* Classify the leaf translation for a kernel virtual address by reading each
 * table slot through the direct map, with raw x86-64 level constants.
 * Returns the level of the leaf (0 = 4 KiB, 1 = 2 MiB, 2 = 1 GiB) or -1 when
 * the address is not mapped.
 */
static int bm_leaf(struct uk_pagetable *pt, __vaddr_t va,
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
#define BM_CAN_WALK 0
static int bm_leaf(struct uk_pagetable *pt __unused, __vaddr_t va __unused,
		   unsigned long *pte_out __unused)
{
	return -1;
}
#endif /* CONFIG_ARCH_X86_64 */

/* Leaf-count snapshot. ukpaging's per-level counters exist only with
 * CONFIG_LIBUKPAGING_STATS=y: without them the fields stay zero, the
 * assertions that would read them are skipped (they would be vacuous), and
 * the leaf walk - the primary witness - works in either build.
 */
struct bm_snap {
	unsigned long lx[UK_PAL_PT_LEVELS];
	int stats;
};

static void bm_snap_get(struct uk_pagetable *pt __unused, struct bm_snap *s)
{
	unsigned int l;

	for (l = 0; l < (unsigned int)UK_PAL_PT_LEVELS; l++) {
#ifdef CONFIG_LIBUKPAGING_STATS
		s->lx[l] = pt->nr_lx_pages[l];
#else /* !CONFIG_LIBUKPAGING_STATS */
		s->lx[l] = 0;
#endif /* CONFIG_LIBUKPAGING_STATS */
	}
#ifdef CONFIG_LIBUKPAGING_STATS
	s->stats = 1;
#else /* !CONFIG_LIBUKPAGING_STATS */
	s->stats = 0;
#endif /* CONFIG_LIBUKPAGING_STATS */
}

static void bm_snap_dump(const char *tag, const struct bm_snap *a,
			 const struct bm_snap *b)
{
	if (!b->stats) {
		uk_pr_info("ukvmem-bootmap: %s leaf counters need CONFIG_LIBUKPAGING_STATS=y\n",
			   tag);
		return;
	}
	uk_pr_info("ukvmem-bootmap: %s dlx0=%ld dlx1=%ld dlx2=%ld\n", tag,
		   (long)(b->lx[0] - a->lx[0]), (long)(b->lx[1] - a->lx[1]),
		   (long)(b->lx[2] - a->lx[2]));
}

/* Touch [va, va+len) 4 KiB at a time */
static void bm_fill(__vaddr_t va, __sz len, unsigned char pat)
{
	__vaddr_t v;

	for (v = va; v < va + len; v += BM_PAGE)
		*(volatile unsigned char *)(uintptr_t)v = pat;
}

UK_TESTCASE(ukvmem_bootmap, test_0_heap_eager_backing)
{
#define BM_HEAP_MIN_EAGER                                                      \
	(32UL * BM_MIB)	     /* floor for the eager pre-mapping                \
			      */
#define BM_HEAP_MAX_WIN 1024 /* largest-page windows sampled */
#define BM_BURST_BLOCKS 256
#define BM_BURST_ROUNDS 8
#define BM_BURST_LARGE (4UL * BM_MIB)
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	struct uk_vma *vma, *heap = NULL;
	struct bm_snap a, b;
	__vaddr_t va;
	unsigned long huge = 0, slack = 0, unmapped = 0, tail_first = 0;
	unsigned long first_small = 0;
	int top = bm_top_level(), lvl, i, r, rc = 0;
	void *blocks[BM_BURST_BLOCKS];

	/* The heap VMA is what ukboot puts over the eagerly mapped heap */
	uk_list_for_each_entry(vma, &vas->vma_list, vma_list)
	{
		if (vma->name && !strcmp(vma->name, "heap")) {
			heap = vma;
			break;
		}
	}
	UK_TEST_ASSERTF(heap != NULL, "no 'heap' VMA: ukboot does not "
				      "pre-map the heap [Ticket 8921c68fee]");
	UK_TEST_ASSERTF(top >= BM_HUGE_LVL,
			"build has no large pages: the "
			"eager heap pre-mapping cannot be large");

	uk_pr_info("ukvmem-bootmap: heap VMA 0x%lx-0x%lx (%lu MiB), top leaf "
		   "level %d\n",
		   (unsigned long)heap->start, (unsigned long)heap->end,
		   (unsigned long)((heap->end - heap->start) / BM_MIB), top);

	if (BM_CAN_WALK) {
		/* Leading run of largest-page windows: that is the eager
		 * pre-mapping, and it must be large leaves end to end.
		 */
		for (va = heap->start; va < heap->end && huge < BM_HEAP_MAX_WIN;
		     va += BM_HUGE) {
			lvl = bm_leaf(pt, va, NULL);
			if (lvl < BM_HUGE_LVL)
				break;
			huge++;
		}
		/* ukboot maps the eager size rounded down to a largest page
		 * plus a fixed handful of bootstrap pages, so at most one
		 * window of 4 KiB leaves may follow the run.
		 */
		for (; va < heap->end && slack < 4; va += BM_HUGE) {
			lvl = bm_leaf(pt, va, NULL);
			if (lvl < 0)
				break;
			if (lvl != 0)
				break;
			if (!first_small)
				first_small = (unsigned long)va;
			slack++;
		}
		tail_first = (unsigned long)va;
		for (; va < heap->end && unmapped < 4; va += BM_HUGE)
			if (bm_leaf(pt, va, NULL) >= 0)
				break;

		uk_pr_info(
		    "ukvmem-bootmap: eager heap = %lu MiB in lx>=1, trailing 4 "
		    "KiB windows = %lu, unmapped tail from 0x%lx (%lu MiB)\n",
		    (unsigned long)(huge * BM_HUGE / BM_MIB), slack, tail_first,
		    (unsigned long)((heap->end - tail_first) / BM_MIB));
		if (first_small)
			uk_pr_info("ukvmem-bootmap: first 4 KiB heap window at "
				   "0x%lx\n",
				   first_small);

		UK_TEST_EXPECT(huge * BM_HUGE >= BM_HEAP_MIN_EAGER);
		/* A long run of 4 KiB leaves means the pre-mapping did not ask
		 * for large pages: ukboot's uk_paging_page_map() call must be
		 * left without a forced size so ukpaging picks the largest.
		 */
		UK_TEST_EXPECT(slack <= 1);
		UK_TEST_EXPECT(tail_first >= heap->start + BM_HUGE);
		UK_TEST_EXPECT(unmapped <= 1);
	}

	/* An allocation burst from the capped heap must not create a single
	 * leaf: every frame it hands out is already backed, so no allocation
	 * can take a page fault - and with that, none inside the allocator's
	 * leaf critical section.
	 */
	bm_snap_get(pt, &a);
	for (r = 0; r < BM_BURST_ROUNDS && !rc; r++) {
		for (i = 0; i < BM_BURST_BLOCKS; i++) {
			blocks[i] = uk_malloc(uk_alloc_get_default(),
					      64 + (i % 16) * 128);
			if (unlikely(!blocks[i])) {
				rc = -ENOMEM;
				break;
			}
			memset(blocks[i], (unsigned char)i,
			       64 + (i % 16) * 128);
		}
		for (i = BM_BURST_BLOCKS - 1; i >= 0; i--)
			if (blocks[i])
				uk_free(uk_alloc_get_default(), blocks[i]);
	}
	bm_snap_get(pt, &b);
	bm_snap_dump("heap-alloc-burst", &a, &b);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (b.stats) {
		UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0], 0);
		UK_TEST_EXPECT_SNUM_EQ(b.lx[1] - a.lx[1], 0);
	}

	/* A large request uses the same allocator and stays inside the eager
	 * region as well
	 */
	bm_snap_get(pt, &a);
	{
		void *big = uk_malloc(uk_alloc_get_default(), BM_BURST_LARGE);

		UK_TEST_ASSERTF(big != NULL,
				"capped heap cannot serve a %lu MiB request",
				BM_BURST_LARGE / BM_MIB);
		bm_fill((__vaddr_t)(uintptr_t)big, BM_BURST_LARGE, 0x5a);
		uk_free(uk_alloc_get_default(), big);
	}
	bm_snap_get(pt, &b);
	bm_snap_dump("heap-large-alloc", &a, &b);
	if (b.stats) {
		UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0], 0);
		UK_TEST_EXPECT_SNUM_EQ(b.lx[1] - a.lx[1], 0);
	}
}

UK_TESTCASE(ukvmem_bootmap, test_1_directmap_covers_ram_in_large_leaves)
{
#define BM_DM_MAX_WIN 512UL
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	__paddr_t ram = pt->fa->total_memory, pa;
	unsigned long win = 0, missing = 0, first_missing = 0;
	unsigned long lvl_cnt[UK_PAL_PT_LEVELS] = {0};
	int top = bm_top_level(), lvl;

	UK_TEST_ASSERTF(ram != 0, "frame allocator reports no memory");

	/* The direct map is one offset window, printed here because it is a hard
	 * ceiling on the memory the kernel can reach through it:
	 * pgarch_directmap_paddr_to_vaddr() asserts paddr < that size, so RAM
	 * above it (512 GiB on x86-64 with 4-level tables) cannot be
	 * direct-mapped at all - no frame allocator metadata, no DMA, and no
	 * walker like this one.
	 */
	uk_pr_info("ukvmem-bootmap: %lu MiB RAM, direct map area 0x%lx-0x%lx "
		   "(size %lu GiB), top leaf level %d\n",
		   (unsigned long)(ram / BM_MIB),
		   (unsigned long)PGARCH_DIRECTMAP_AREA_START,
		   (unsigned long)PGARCH_DIRECTMAP_AREA_END,
		   (unsigned long)(PGARCH_DIRECTMAP_AREA_SIZE / (1UL << 30)), top);

	UK_TEST_ASSERTF(ram < PGARCH_DIRECTMAP_AREA_SIZE,
			"RAM does not fit the direct map area (%lu GiB)",
			(unsigned long)(PGARCH_DIRECTMAP_AREA_SIZE / (1UL << 30)));

	if (!BM_CAN_WALK) {
		uk_pr_info("ukvmem-bootmap: no leaf walker for this arch: "
			   "coverage and leaf size not checked\n");
		return;
	}

	/* Sample each largest-page window of RAM, bounded to keep the case
	 * quick, then the last window below the end of memory - that is where
	 * a truncated tail would hide.
	 */
	for (pa = ALIGN_UP((__paddr_t)BM_MIB, BM_HUGE); pa < ram;
	     pa += BM_HUGE) {
		if (win >= BM_DM_MAX_WIN)
			break;
		lvl = bm_leaf(pt, pgarch_directmap_paddr_to_vaddr(pa), NULL);
		if (lvl < 0) {
			missing++;
			if (!first_missing)
				first_missing = (unsigned long)pa;
			continue;
		}
		if (lvl < UK_PAL_PT_LEVELS)
			lvl_cnt[lvl]++;
		win++;
	}
	pa = ALIGN_DOWN(ram - 1, BM_HUGE);
	lvl = bm_leaf(pt, pgarch_directmap_paddr_to_vaddr(pa), NULL);
	uk_pr_info("ukvmem-bootmap: last window 0x%lx -> leaf level %d\n",
		   (unsigned long)pa, lvl);
	UK_TEST_EXPECT(lvl >= 0);

	uk_pr_info("ukvmem-bootmap: direct map: %lu windows lx0=%lu lx1=%lu "
		   "lx2=%lu, missing=%lu\n",
		   win, lvl_cnt[0], lvl_cnt[1], lvl_cnt[2], missing);
	if (first_missing)
		uk_pr_err("ukvmem-bootmap: first unmapped frame at 0x%lx\n",
			  first_missing);

	/* Every frame must be reachable through the direct map: these walkers,
	 * DMA mappings and paddr_to_vaddr() all depend on it.
	 */
	UK_TEST_EXPECT_SNUM_EQ(missing, 0);
	UK_TEST_EXPECT(win > 0);
	/* This is what B.1a is about: RAM is not backed by 4 KiB direct-map
	 * leaves. A few smaller windows are legitimate - the top of a physical
	 * region that does not fill a largest page, and the frames the kernel
	 * image and the page tables occupy - so the gate is on the bulk.
	 */
	UK_TEST_EXPECT(lvl_cnt[0] <= win / 100);
	if (top >= 2)
		UK_TEST_ASSERTF(lvl_cnt[2] > 0,
				"no 1 GiB direct-map leaves: "
				"B.1a regressed [Ticket 4513284945]");
	else
		UK_TEST_ASSERTF(lvl_cnt[1] > 0,
				"no 2 MiB direct-map leaves: "
				"B.1a regressed [Ticket 4513284945]");
}

UK_TESTCASE(ukvmem_bootmap, test_2_global_demand_in_granularity)
{
#define BM_T2_LEN (32UL * BM_MIB)
#define BM_T2_BASE 0x0000600090000000ULL /* clear of test_vmem_hugepage.c */
	const unsigned int demand_lvl =
	    UK_PAGING_PAGE_SHIFT_Lx(CONFIG_LIBUKVMEM_DEMAND_PAGE_IN_SIZE);
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	struct bm_snap a, b;
	__vaddr_t va = BM_T2_BASE, v;
	__sz free_before, free_after;
	unsigned long lvl_cnt[UK_PAL_PT_LEVELS] = {0}, win = 0;
	__nsec t0, t1;
	int rc, lvl, expect;

	/* The knob only applies to VMAs without a page-size preference
	 * (page_lvl < 0), and the fault path clamps it to what the alignment
	 * and the page tables allow.
	 */
	expect = MIN((int)demand_lvl, bm_top_level());
	if (!UK_PAGING_PAGE_Lx_HAS(expect))
		expect = 0;

	uk_pr_info("ukvmem-bootmap: CONFIG_LIBUKVMEM_DEMAND_PAGE_IN_SIZE=%u -> "
		   "level %d, effective %d\n",
		   CONFIG_LIBUKVMEM_DEMAND_PAGE_IN_SIZE, (int)demand_lvl,
		   expect);

	rc = uk_vma_map_anon(vas, &va, BM_T2_LEN, UK_PAGING_PAGE_ATTR_PROT_RW, 0, "b1a-demand");
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ(va, BM_T2_BASE);

	/* free_memory is in bytes: its drop across the fill is the frames
	 * this region ended up costing, page tables included (the RSS
	 * proxy for comparing page-in granularities).
	 */
	free_before = pt->fa->free_memory;
	bm_snap_get(pt, &a);
	t0 = ukplat_monotonic_clock();
	bm_fill(va, BM_T2_LEN, 0x3c);
	t1 = ukplat_monotonic_clock();
	bm_snap_get(pt, &b);
	free_after = pt->fa->free_memory;

	if (BM_CAN_WALK) {
		/* One address per largest-page window is enough: a window that
		 * came in as a large leaf reads back that leaf wherever it is
		 * sampled.
		 */
		for (v = va; v < va + BM_T2_LEN; v += BM_HUGE) {
			lvl = bm_leaf(pt, v, NULL);
			UK_TEST_EXPECT_SNUM_GE(lvl, 0);
			if (lvl >= 0 && lvl < UK_PAL_PT_LEVELS)
				lvl_cnt[lvl]++;
			win++;
		}
	}

	uk_pr_info(
	    "ukvmem-bootmap: %lu MiB demand paged in %lu ms: %lu largest-page "
	    "windows -> lx0=%lu lx1=%lu | dlx0=%ld dlx1=%ld dlx2=%ld | frames "
	    "%lu MiB\n",
	    (unsigned long)(BM_T2_LEN / BM_MIB),
	    (unsigned long)((t1 - t0) / 1000000ULL), win, lvl_cnt[0],
	    lvl_cnt[1], (long)(b.lx[0] - a.lx[0]), (long)(b.lx[1] - a.lx[1]),
	    (long)(b.lx[2] - a.lx[2]),
	    (unsigned long)((free_before - free_after) / BM_MIB));

	if (BM_CAN_WALK) {
		if (expect >= BM_HUGE_LVL) {
			/* Aligned bounds, so the whole window comes in as
			 * large leaves and no 4 KiB one is created at all
			 */
			UK_TEST_EXPECT_SNUM_EQ(lvl_cnt[0], 0);
			UK_TEST_EXPECT_SNUM_EQ(lvl_cnt[BM_HUGE_LVL], win);
			if (b.stats)
				UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0], 0);
		} else if (b.stats) {
			/* Counters say it exactly: every page of the region came
			 * in as its own 4 KiB leaf, none as a large one
			 */
			UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0],
					       BM_T2_LEN / BM_PAGE);
			UK_TEST_EXPECT_SNUM_EQ(
			    b.lx[BM_HUGE_LVL] - a.lx[BM_HUGE_LVL], 0);
		}
	}

	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, BM_T2_LEN, 0), 0);

	/* The other half of the trade-off, and the reason a large default is a
	 * policy choice rather than a free win: the same size region touched
	 * sparsely - one page per largest-page window, which is what a
	 * mostly-empty arena or a sparse file looks like. With a large
	 * page-in granularity every touch backs its whole window, so the
	 * frames spent grow by the window size while the useful bytes stay
	 * the same.
	 */
	va = BM_T2_BASE;
	rc = uk_vma_map_anon(vas, &va, BM_T2_LEN, UK_PAGING_PAGE_ATTR_PROT_RW, 0,
			     "b1a-sparse");
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);

	free_before = pt->fa->free_memory;
	bm_snap_get(pt, &a);
	for (v = va; v < va + BM_T2_LEN; v += BM_HUGE)
		*(volatile unsigned char *)(uintptr_t)v = 0x77;
	bm_snap_get(pt, &b);
	free_after = pt->fa->free_memory;

	uk_pr_info("ukvmem-bootmap: sparse touch of the same %lu MiB: %lu pages written -> dlx0=%ld dlx1=%ld | frames %lu MiB\n",
		   (unsigned long)(BM_T2_LEN / BM_MIB),
		   (unsigned long)(BM_T2_LEN / BM_HUGE),
		   (long)(b.lx[0] - a.lx[0]), (long)(b.lx[1] - a.lx[1]),
		   (unsigned long)((free_before - free_after) / BM_MIB));

	/* The mapping is as large as the granularity asks for, no matter how
	 * little of it was used: 16 leaves of the level that the knob selects.
	 */
	if (b.stats) {
		if (expect >= BM_HUGE_LVL) {
			UK_TEST_EXPECT_SNUM_EQ(b.lx[1] - a.lx[1],
					       BM_T2_LEN / BM_HUGE);
			UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0], 0);
		} else {
			UK_TEST_EXPECT_SNUM_EQ(b.lx[0] - a.lx[0],
					       BM_T2_LEN / BM_HUGE);
			UK_TEST_EXPECT_SNUM_EQ(b.lx[1] - a.lx[1], 0);
		}
	}

	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, BM_T2_LEN, 0), 0);
}

/* The eager pre-mapping and the heap allocator's initialization domain are
 * computed from the same expression in ukboot's heap_init() today, and they
 * are the two things that must stay equal: bbuddy serves its domain and
 * nothing else, and an address in that domain that is not mapped faults on
 * first touch inside the allocator's IRQ-off leaf section - the exact
 * circular wait the eager mapping was introduced to remove
 * [Ticket 8921c68fee]. test_0 watches the eager run through the heap VMA;
 * this case asks the live allocator what its domain is (uk_allocbbuddy_domain,
 * [Ticket 178]) and walks that span leaf by leaf, so any future change that
 * lets the domain outrun the mapping - growth through uk_alloc_addmem(),
 * reordered boot steps, a per-core carve that forgets to map - turns this
 * case red instead of turning malloc into a landmine.
 */
UK_TESTCASE(ukvmem_bootmap, test_3_heap_domain_is_mapped_in_full)
{
#if !BM_CAN_WALK || !defined(CONFIG_LIBUKBOOT_INITBBUDDY)
	uk_pr_info("ukvmem-bootmap: heap domain case needs the x86-64 direct map and bbuddy as the default heap allocator\n");
#else
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	struct uk_vma *vma, *heap = NULL;
	__uptr dbase = 0;
	__sz dlen;
	__vaddr_t va;
	unsigned int win = 0, large = 0, small = 0;
	int lvl;

	dlen = uk_allocbbuddy_domain(uk_alloc_get_default(), &dbase);
	UK_TEST_ASSERTF(dlen != 0, "default heap allocator is not a bbuddy "
				   "instance: the ukboot heap domain is not "
				   "what this case gates");

	uk_list_for_each_entry(vma, &vas->vma_list, vma_list)
	{
		if (vma->name && !strcmp(vma->name, "heap")) {
			heap = vma;
			break;
		}
	}
	UK_TEST_ASSERTF(heap != NULL, "no 'heap' VMA");
	UK_TEST_ASSERTF(dbase >= heap->start && dbase + dlen <= heap->end,
			"heap allocator domain 0x%lx+%lu MiB lies outside the 'heap' VMA 0x%lx-0x%lx: the allocator can serve memory with no VMA behind it",
			(unsigned long)dbase,
			(unsigned long)(dlen / BM_MIB),
			(unsigned long)heap->start,
			(unsigned long)heap->end);

	/* Every 2 MiB window the allocator can reach must already be a
	 * leaf: no demand fault is reachable through the heap allocator.
	 * The domain starts part-way into its first window (ukboot's
	 * eager mapping starts at the aligned heap base below it, and
	 * the allocator's own bookkeeping is carved at the head of the
	 * domain), so the walk covers whole windows from the enclosing
	 * aligned start. Only the trailing partial window may be 4 KiB
	 * backed (HEAP_INITIAL_PAGES is not a multiple of a large page).
	 */
	for (va = (__vaddr_t)(dbase & ~((__uptr)BM_HUGE - 1));
	     va < (__vaddr_t)(dbase + dlen); va += BM_HUGE) {
		lvl = bm_leaf(pt, va, NULL);
		UK_TEST_ASSERTF(lvl >= 0,
				"heap domain window 0x%lx is not mapped: the allocator can hand out unmapped memory [Ticket 178]",
				(unsigned long)va);
		win++;
		if (lvl == 0)
			small++;
		else
			large++;
	}
	UK_TEST_EXPECT(small <= 1);

	uk_pr_info("ukvmem-bootmap: heap domain 0x%lx+%lu MiB fully mapped: %u windows, %u large-leaf, %u 4-KiB\n",
		   (unsigned long)dbase, (unsigned long)(dlen / BM_MIB),
		   win, large, small);
#endif /* !BM_CAN_WALK || !CONFIG_LIBUKBOOT_INITBBUDDY */
}

/*
 * [Ticket 5761806920] The heap-cap gate: the default allocator must serve
 * a working set past its boot-time domain by growing from the frame
 * allocator, and every byte it then hands out must already be mapped -
 * the map-before-addmem invariant of [Ticket 8921c68fee] extended to the
 * growth path. On a heap that does not grow, allocation #16 (the one
 * past the eager domain) returns NULL and this case fails; with the
 * grower armed it succeeds, the domain grows, and the walk proves the
 * grown windows are present (a hole here means bbuddy serves unmapped
 * memory - the landmine this ticket exists to keep removed). The leaf
 * mix of the grown windows is printed, not asserted: grown frames come
 * from a used frame allocator and may not pair into large leaves, and
 * leaf size is a TLB property, not a correctness one.
 */
UK_TESTCASE(ukvmem_bootmap, test_4_heap_grows)
{
#if !BM_CAN_WALK || !defined(CONFIG_LIBUKBOOT_INITBBUDDY)
	uk_pr_info("ukvmem-bootmap: grow case needs the x86-64 direct map and "
		   "bbuddy as the default heap allocator\n");
#else
	struct uk_alloc *a = uk_alloc_get_default();
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_pagetable *pt = vas->pt;
	struct uk_vma *vma, *heap = NULL;
	__uptr dbase = 0;
	__sz d0, d1;
	void *hold = NULL, *p;
	unsigned int n = 0, win = 0, large = 0, small = 0;
	unsigned long served = 0;
	/* 60 MiB, not 64: the allocator serves powers-of-two page
	 * counts, so a request of exactly 64 MiB plus its header
	 * rounds up to a 128 MiB chunk - and a grown batch hands over
	 * 128 MiB minus its own bookkeeping carve, just below that
	 * order. Below the cliff, each request consumes the chunk
	 * size it names and the gate measures growth, not rounding.
	 */
	const unsigned long chunk_mib = 60;
	__vaddr_t va;
	int lvl;

	d0 = uk_allocbbuddy_domain(a, &dbase);
	UK_TEST_ASSERTF(d0 != 0, "default heap allocator is not a bbuddy "
				 "instance");

	/* Cross the boot-domain ceiling by 256 MiB: well past any
	 * batch or bookkeeping margin, so a heap that cannot grow dies
	 * on the first request past the domain.
	 */
	while ((served + chunk_mib) * BM_MIB <= d0 + 256 * BM_MIB) {
		p = uk_malloc(a, chunk_mib * BM_MIB);
		UK_TEST_ASSERTF(
		    p != NULL,
		    "heap allocation %u (cumulative %lu MiB) failed with "
		    "domain %lu MiB: the default heap cannot grow past its "
		    "boot-time domain [Ticket 5761806920]",
		    n, served + chunk_mib, (unsigned long)(d0 / BM_MIB));
		if (!p)
			break;
		*(void **)p = hold;
		hold = p;
		n++;
		served += chunk_mib;
	}

	d1 = uk_allocbbuddy_domain(a, &dbase);
	UK_TEST_ASSERTF(d1 > d0, "heap domain did not grow: %lu -> %lu MiB",
			(unsigned long)(d0 / BM_MIB),
			(unsigned long)(d1 / BM_MIB));

	/* Probe the boot/growth boundary page by page: sampling the start of
	 * each 2 MiB window misses holes within the first grown window. */
	for (va = (__vaddr_t)(dbase + d0); va < dbase + d0 + BM_HUGE;
	     va += BM_PAGE)
		UK_TEST_ASSERTF(bm_leaf(pt, va, NULL) >= 0,
				"heap growth boundary page 0x%lx is not mapped",
				(unsigned long)va);

	uk_list_for_each_entry(vma, &vas->vma_list, vma_list)
	{
		if (vma->name && !strcmp(vma->name, "heap")) {
			heap = vma;
			break;
		}
	}
	UK_TEST_ASSERTF(heap != NULL, "no 'heap' VMA");
	UK_TEST_ASSERTF(dbase >= heap->start && dbase + d1 <= heap->end,
			"grown heap domain 0x%lx+%lu MiB outside the 'heap' "
			"VMA 0x%lx-0x%lx",
			(unsigned long)dbase, (unsigned long)(d1 / BM_MIB),
			(unsigned long)heap->start, (unsigned long)heap->end);

	for (va = (__vaddr_t)(dbase & ~((__uptr)BM_HUGE - 1));
	     va < (__vaddr_t)(dbase + d1); va += BM_HUGE) {
		lvl = bm_leaf(pt, va, NULL);
		UK_TEST_ASSERTF(
		    lvl >= 0,
		    "grown heap domain window 0x%lx is not mapped: the "
		    "allocator serves unmapped memory [Ticket 5761806920]",
		    (unsigned long)va);
		win++;
		if (lvl == 0)
			small++;
		else
			large++;
	}

	uk_pr_info("ukvmem-bootmap: grown domain 0x%lx+%lu MiB fully mapped: "
		   "%u windows, %u large-leaf, %u 4-KiB\n",
		   (unsigned long)dbase, (unsigned long)(d1 / BM_MIB), win,
		   large, small);
	uk_pr_info("ukvmem-bootmap: heap-grow: served %lu MiB past boot domain "
		   "%lu MiB; domain %lu -> %lu MiB\n",
		   served, (unsigned long)(d0 / BM_MIB),
		   (unsigned long)(d0 / BM_MIB), (unsigned long)(d1 / BM_MIB));

	while (hold) {
		p = *(void **)hold;
		uk_free(a, hold);
		hold = p;
	}
#endif /* !BM_CAN_WALK || !CONFIG_LIBUKBOOT_INITBBUDDY */
}

uk_testsuite_register(ukvmem_bootmap, NULL);

#endif /* CONFIG_LIBUKPAGING */