/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Unit tests for lib/ukallocpool: arena initialization, the lock-free
 * LIFO fast path, batch take/return, the uk_alloc interface, 2 MiB
 * aligned arena backing, the cross-CPU return ingress path and a small
 * alloc/free churn micro-benchmark against the default allocator.
 * [Ticket 30f5e4b2de]
 */

#include <errno.h>

#include <uk/alloc.h>
#include <uk/alloc_impl.h>
#include <uk/allocpool.h>
#include <uk/essentials.h>
#include <uk/lockstat.h>
#include <uk/plat/time.h>
#include <uk/print.h>
#include <uk/test.h>

#define TEST_OBJ_LEN 256
#define TEST_OBJ_ALIGN 64
#define TEST_ARENA_LEN 16384
static char test_arena[TEST_ARENA_LEN] __align(4096);

UK_TESTCASE(ukallocpool, test_init_fail)
{
	struct uk_allocpool *p;

	/* NULL base and too-short ranges are rejected */
	p = uk_allocpool_init(NULL, TEST_ARENA_LEN, TEST_OBJ_LEN,
			      TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NULL(p);

	p = uk_allocpool_init(test_arena, 16, TEST_OBJ_LEN, TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NULL(p);
}

UK_TESTCASE(ukallocpool, test_lifo_and_exhaustion)
{
	struct uk_allocpool *p;
	unsigned int i, max;
	void *first;

	p = uk_allocpool_init(test_arena, TEST_ARENA_LEN, TEST_OBJ_LEN,
			      TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);

	max = uk_allocpool_maxcount(p);
	UK_TEST_EXPECT_SNUM_GT((long)max, 0);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p), (long)max);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_objlen(p),
			       (long)ALIGN_UP(TEST_OBJ_LEN, TEST_OBJ_ALIGN));

	first = uk_allocpool_take(p);
	UK_TEST_EXPECT_NOT_NULL(first);
	UK_TEST_EXPECT(IS_ALIGNED((__sz)first, TEST_OBJ_ALIGN));
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)(max - 1));

	/* Drain the pool */
	for (i = 1; i < max; i++)
		UK_TEST_EXPECT_NOT_NULL(uk_allocpool_take(p));
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p), 0);

	/* The next take fails with ENOMEM */
	errno = 0;
	UK_TEST_EXPECT_NULL(uk_allocpool_take(p));
	UK_TEST_EXPECT_SNUM_EQ(errno, ENOMEM);

	/* Returning makes one object available again; LIFO order */
	uk_allocpool_return(p, first);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p), 1);
	UK_TEST_EXPECT_PTR_EQ(uk_allocpool_take(p), first);
}

UK_TESTCASE(ukallocpool, test_batch)
{
	struct uk_allocpool *p;
	void *objs[8];
	unsigned int taken;

	p = uk_allocpool_init(test_arena, TEST_ARENA_LEN, TEST_OBJ_LEN,
			      TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);

	taken = uk_allocpool_take_batch(p, objs, 8);
	UK_TEST_EXPECT_SNUM_EQ((long)taken, 8);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)(uk_allocpool_maxcount(p) - 8));

	uk_allocpool_return_batch(p, objs, taken);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)uk_allocpool_maxcount(p));
}

UK_TESTCASE(ukallocpool, test_ukalloc_iface)
{
	struct uk_allocpool *p;
	struct uk_alloc *a;
	void *obj, *obj2, *mem;

	p = uk_allocpool_init(test_arena, TEST_ARENA_LEN, TEST_OBJ_LEN,
			      TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);
	a = uk_allocpool2ukalloc(p);

	UK_TEST_EXPECT_SNUM_EQ((long)uk_alloc_maxalloc(a),
			       (long)uk_allocpool_objlen(p));

	obj = uk_malloc(a, TEST_OBJ_LEN);
	UK_TEST_EXPECT_NOT_NULL(obj);
	obj2 = uk_malloc(a, TEST_OBJ_LEN);
	UK_TEST_EXPECT_NOT_NULL(obj2);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)(uk_allocpool_maxcount(p) - 2));

	/* netbuf-style path: uk_memalign() + uk_free() on the pool */
	UK_TEST_EXPECT_SNUM_EQ(uk_posix_memalign(a, &mem, 16, 64), 0);
	UK_TEST_EXPECT_NOT_NULL(mem);

	uk_free(a, obj);
	uk_free(a, obj2);
	uk_free(a, mem);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)uk_allocpool_maxcount(p));
	UK_TEST_EXPECT_SNUM_EQ((long)uk_alloc_availmem(a),
			       (long)uk_allocpool_maxcount(p) *
				   (long)uk_allocpool_objlen(p));
}

UK_TESTCASE(ukallocpool, test_arena_2mb)
{
	struct uk_alloc *da = uk_alloc_get_default();
	struct uk_alloc *a;
	struct uk_allocpool *p;
	__ssz avail_before, total_before;
	void *mem;

	avail_before = uk_alloc_availmem(da);
	total_before = uk_alloc_availmem_total();

	p = uk_allocpool_alloc_aligned(da, 256, 2048, TEST_OBJ_ALIGN,
				       UK_ALLOCPOOL_ARENA_ALIGN_2MB);
	if (!p) {
		/* A small or fragmented default heap may not have a
		 * 2 MiB aligned span; not a test failure.
		 */
		uk_pr_info("ukallocpool: 2 MiB arena test skipped (no aligned "
			   "span)\n");
		return;
	}

	/* The pool header sits at the arena base: the arena alignment
	 * contract is observable on the pool pointer itself.
	 */
	UK_TEST_EXPECT(IS_ALIGNED((__sz)p, UK_ALLOCPOOL_ARENA_ALIGN_2MB));
	UK_TEST_EXPECT_SNUM_GE((long)uk_allocpool_maxcount(p), 256);
	a = uk_allocpool2ukalloc(p);

	/* uk_netbuf_alloc_buf() style: uk_memalign() of a fixed size,
	 * uk_free() to hand it back: neither touches a shared allocator
	 * lock on the pool's fast path.
	 */
	mem = uk_memalign(a, TEST_OBJ_ALIGN, 2048);
	UK_TEST_EXPECT_NOT_NULL(mem);
	UK_TEST_EXPECT(IS_ALIGNED((__sz)mem, TEST_OBJ_ALIGN));
	uk_free(a, mem);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)uk_allocpool_maxcount(p));
	/* Releasing a parented pool unregisters its uk_alloc interface
	 * and returns the whole 2 MiB arena to the parent. Regression
	 * case for the uk_allocpool_free() UK_CRASH. [Ticket 30f5e4b2de]
	 */
	uk_allocpool_free(p);
	UK_TEST_EXPECT_SNUM_GE((long)uk_alloc_availmem(da), (long)avail_before);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_alloc_availmem_total(),
			       (long)total_before);
}

UK_TESTCASE(ukallocpool, test_free_parented)
{
	struct uk_alloc *da = uk_alloc_get_default();
	struct uk_alloc *a;
	struct uk_allocpool *p;
	__ssz avail_before, total_before;
	void *obj, *obj2;

	avail_before = uk_alloc_availmem(da);
	total_before = uk_alloc_availmem_total();

	p = uk_allocpool_alloc(da, 64, TEST_OBJ_LEN, TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);
	a = uk_allocpool2ukalloc(p);

	/* The pool's interface is registered while it lives */
	UK_TEST_EXPECT_SNUM_EQ((long)uk_alloc_unregister(a), 0);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_alloc_unregister(a), -ENOENT);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_alloc_register(a), 0);

	obj = uk_malloc(a, TEST_OBJ_LEN);
	UK_TEST_EXPECT_NOT_NULL(obj);
	obj2 = uk_malloc(a, TEST_OBJ_LEN);
	UK_TEST_EXPECT_NOT_NULL(obj2);
	uk_free(a, obj);
	uk_free(a, obj2);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)uk_allocpool_maxcount(p));

	/* Releasing the pool unregisters the interface and returns the
	 * arena to the parent allocator. Regression case for the
	 * uk_allocpool_free() UK_CRASH. [Ticket 30f5e4b2de]
	 */
	uk_allocpool_free(p);
	UK_TEST_EXPECT_SNUM_GE((long)uk_alloc_availmem(da), (long)avail_before);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_alloc_availmem_total(),
			       (long)total_before);
}

UK_TESTCASE(ukallocpool, test_obj_in_arena)
{
	struct uk_allocpool *p;
	void *first;
	__sz obj_len;
	unsigned int max;

	p = uk_allocpool_init(test_arena, TEST_ARENA_LEN, TEST_OBJ_LEN,
			      TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);
	max = uk_allocpool_maxcount(p);
	obj_len = uk_allocpool_objlen(p);
	UK_TEST_EXPECT_SNUM_GE((long)max, 3);

	/* The first take hands out the first slot: that address is the
	 * arena start and fixes the alignment and stride of all slots.
	 */
	first = uk_allocpool_take(p);
	UK_TEST_EXPECT_NOT_NULL(first);
	UK_TEST_EXPECT(uk_allocpool_obj_in_arena(p, first));
	UK_TEST_EXPECT(uk_allocpool_obj_in_arena(
	    p, (char *)first + ((__sz)max - 1) * obj_len));

	/* The pool header at the arena base is not an object: the old
	 * lower bound (obj >= base) accepted it because base itself is
	 * aligned. Rejected now. [Ticket 4ca1128fb3]
	 */
	UK_TEST_EXPECT(!uk_allocpool_obj_in_arena(p, test_arena));
	/* Aligned, inside the old accepted range, but still in the
	 * header/padding area below the first slot.
	 */
	UK_TEST_EXPECT(
	    !uk_allocpool_obj_in_arena(p, (char *)first - TEST_OBJ_ALIGN));

	/* Aligned to obj_align but off the obj_len stride: between two
	 * slots, can never have been handed out. [Ticket 4ca1128fb3]
	 */
	UK_TEST_EXPECT(!uk_allocpool_obj_in_arena(p, (char *)first + obj_len +
							 TEST_OBJ_ALIGN));

	/* One slot past the arena end and NULL. */
	UK_TEST_EXPECT(
	    !uk_allocpool_obj_in_arena(p, (char *)first + (__sz)max * obj_len));
	UK_TEST_EXPECT(!uk_allocpool_obj_in_arena(p, NULL));

	uk_allocpool_return(p, first);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p), (long)max);
}

/*
 * Regression case for ticket b244dd1987: p->obj_len is ALIGN_UP(obj_len,
 * obj_align) and only guaranteed to be a multiple of obj_align, not a
 * power of two. The arena check's slot-stride predicate used IS_ALIGNED(),
 * which is bitwise and only valid on powers of two, so legitimate slots of
 * a non-power-of-two stride pool were rejected: under
 * CONFIG_LIBUKALLOCPOOL_SANITY=y a plain take()/return() churn of such a
 * pool tripped UK_ASSERT in _assert_obj_in_arena() on the first non-slot-0
 * return. uk_netbuf-class pools (obj_len 1536, align 8) hit exactly this.
 *
 * The churn comes first on purpose: on an unfixed SANITY=y build it hits
 * the UK_ASSERT verbatim (serial CRASH, the ticket's claim), while an
 * unfixed non-SANITY build falls through to the predicate checks below
 * and reports the plain test failures.
 */
#define NP2_ALIGN 8
#define NP2_LEN_1536 1536
#define NP2_LEN_24 24
static char np2_arena[16384] __align(4096);

UK_TESTCASE(ukallocpool, test_obj_stride_npow2)
{
	struct uk_allocpool *p;
	void *objs[4], *first;
	__sz obj_len;
	unsigned int i, k, max;
	__uptr top;

	/* --- 1536 B objects, 8 B alignment: stride 0x600, not pow2 --- */
	p = uk_allocpool_init(np2_arena, sizeof(np2_arena), NP2_LEN_1536,
			      NP2_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);
	obj_len = uk_allocpool_objlen(p);
	UK_TEST_EXPECT_SNUM_EQ((long)obj_len, NP2_LEN_1536);
	UK_TEST_EXPECT(!POWER_OF_2(obj_len));
	max = uk_allocpool_maxcount(p);
	UK_TEST_EXPECT_SNUM_GE((long)max, 4);

	/* Normal churn on the owner CPU: take 4 slots, return them in
	 * slot order. Slot 0 (offset 0) passed the old bitwise check;
	 * slot 1 (offset 1536) fails it: (0x600 & ~0x5FF) == 0x200 !=
	 * 0x600. Unfixed + SANITY=y: UK_ASSERT fires on the obj[1]
	 * return. Unfixed + no SANITY: execution reaches the checks
	 * below. [Ticket b244dd1987]
	 */
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_take_batch(p, objs, 4), 4);
	first = objs[0];
	UK_TEST_EXPECT_SNUM_EQ((__uptr)((char *)objs[1] - (char *)first),
			       (long)NP2_LEN_1536);
	for (i = 0; i < 4; i++)
		uk_allocpool_return(p, objs[i]);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p), (long)max);

	/* The predicate must accept every legitimate slot ... */
	for (k = 0; k < 4; k++)
		UK_TEST_EXPECT(uk_allocpool_obj_in_arena(
		    p, (char *)first + (__sz)k * obj_len));
	/* ... and still reject addresses aligned to obj_align but off
	 * the obj_len stride. Note 8 is not a multiple of the 0x600
	 * stride's low-bit pattern, so the old bitwise check rejected
	 * some legit slots and this one too: reject the off-stride
	 * address by construction here, the 24 B pool below shows the
	 * false-accept direction of the same broken predicate.
	 */
	UK_TEST_EXPECT(
	    !uk_allocpool_obj_in_arena(p, (char *)first + obj_len + NP2_ALIGN));

	/* Upper bound in subtraction form: the last legitimate slot is
	 * accepted, one slot past the arena end is not.
	 */
	UK_TEST_EXPECT(uk_allocpool_obj_in_arena(
	    p, (char *)first + ((__sz)max - 1) * obj_len));
	UK_TEST_EXPECT(
	    !uk_allocpool_obj_in_arena(p, (char *)first + (__sz)max * obj_len));

	/* Near-top address (Defect 2 probe): the predicate is pure
	 * arithmetic and never dereferences, so an address just below
	 * UINTPTR_MAX can be fed directly. Request the smallest legal
	 * object: MIN_OBJ_LEN (sizeof(struct uk_list_head), 16 B on
	 * 64-bit) clamps the length up to a power-of-two stride, so the
	 * stride predicate is exact under the old bitwise form too and
	 * the wrap is the sole deciding check: the last stride address
	 * before the wrap satisfies every old check (its `+ obj_len`
	 * sum wraps below POOL_END) and is accepted. Not reachable from
	 * any real unikraft allocation (the heap sits at low addresses)
	 * - this is a soundness probe of the public predicate against a
	 * corrupted caller pointer. [Ticket b244dd1987]
	 */
	p = uk_allocpool_init(np2_arena, sizeof(np2_arena), NP2_ALIGN,
			      NP2_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);
	obj_len = uk_allocpool_objlen(p);
	UK_TEST_EXPECT(POWER_OF_2(obj_len));
	first = uk_allocpool_take(p);
	UK_TEST_EXPECT_NOT_NULL(first);
	top = (__uptr)first +
	      ((((__uptr) ~0UL - (__uptr)first) / obj_len) * obj_len);
	UK_TEST_EXPECT(top + obj_len < top); /* the probe really wraps */
	UK_TEST_EXPECT(!uk_allocpool_obj_in_arena(p, (void *)top));
	uk_allocpool_return(p, first);

	/* --- 24 B objects, 8 B alignment: stride 24, odd multiple --- */
	p = uk_allocpool_init(np2_arena, sizeof(np2_arena), NP2_LEN_24,
			      NP2_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);
	obj_len = uk_allocpool_objlen(p);
	UK_TEST_EXPECT_SNUM_EQ((long)obj_len, NP2_LEN_24);
	UK_TEST_EXPECT(!POWER_OF_2(obj_len));

	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_take_batch(p, objs, 4), 4);
	first = objs[0];
	for (i = 0; i < 4; i++)
		uk_allocpool_return(p, objs[i]);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)uk_allocpool_maxcount(p));

	/* Legit slots: the old check rejected slot 1 (24 & ~23 == 8 !=
	 * 24), slot 2 (48 & ~23 == 32 != 48) and slot 3 (72 & ~23 == 64
	 * != 72) while accepting slot 4 (96). */
	for (k = 0; k < 4; k++)
		UK_TEST_EXPECT(uk_allocpool_obj_in_arena(
		    p, (char *)first + (__sz)k * obj_len));
	/* False-accept direction: first + 32 is obj_align-aligned but
	 * off the 24 B stride, and the old bitwise check ACCEPTED it
	 * (32 & ~23 == 32). A corrupted pointer landing there sailed
	 * through the SANITY guard into the free list. */
	UK_TEST_EXPECT(!uk_allocpool_obj_in_arena(p, (char *)first + 32));
}

#if CONFIG_HAVE_SMP
/* Sentinel owner: a CPU index no real CPU can ever have (CPU_MAXCOUNT
 * is tiny), so returns always take the cross-CPU ingress path and the
 * test can exercise the handoff without a second running CPU.
 */
#define FAKE_REMOTE_OWNER 0x80000000U

UK_TESTCASE(ukallocpool, test_xcpu_return)
{
	struct uk_allocpool *p;
	struct uk_alloc *a;
	unsigned int self;
	void *obj;

	p = uk_allocpool_init(test_arena, TEST_ARENA_LEN, TEST_OBJ_LEN,
			      TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);
	a = uk_allocpool2ukalloc(p);

	/* A freshly created pool is owned by the creating CPU */
	self = uk_allocpool_owner(p);
	UK_TEST_EXPECT_SNUM_EQ(uk_allocpool_set_owner(p, self), 0);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_owner(p), (long)self);

	/* Take an object while this CPU is the owner */
	obj = uk_allocpool_take(p);
	UK_TEST_EXPECT_NOT_NULL(obj);

	/* Re-bind to a foreign owner and release through the uk_alloc
	 * interface, simulating uk_netbuf_free_single() on a queue's
	 * poller CPU releasing a buffer another queue allocated.
	 */
	UK_TEST_EXPECT_SNUM_EQ(uk_allocpool_set_owner(p, FAKE_REMOTE_OWNER), 0);
	uk_free(a, obj);

	/* The object is staged on the ingress list: still counted as
	 * available to the pool.
	 */
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)uk_allocpool_maxcount(p));

	/* Re-bind to this CPU: the next take() drains the ingress list
	 * and hands the object back LIFO.
	 */
	UK_TEST_EXPECT_SNUM_EQ(uk_allocpool_set_owner(p, self), 0);
	UK_TEST_EXPECT_PTR_EQ(uk_allocpool_take(p), obj);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)(uk_allocpool_maxcount(p) - 1));
}

#define XCPU_BATCH 8

/* Foreign-CPU batch return: one ingress-lock acquisition for the whole
 * batch, all objects staged, drained and handed back intact. With the
 * uklockstat knob on, the acquisition counts are measured directly:
 * the batch takes 1, per-object returns take one each.
 * [Ticket 4ca1128fb3]
 */
UK_TESTCASE(ukallocpool, test_xcpu_return_batch)
{
	struct uk_allocpool *p;
	void *objs[XCPU_BATCH], *taken[XCPU_BATCH];
	unsigned int self, i, j;
#if CONFIG_LIBUKLOCKSTAT
	struct uk_lockstat_snapshot before, after;
#endif /* CONFIG_LIBUKLOCKSTAT */

	p = uk_allocpool_init(test_arena, TEST_ARENA_LEN, TEST_OBJ_LEN,
			      TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);
	self = uk_allocpool_owner(p);

	UK_TEST_EXPECT_SNUM_EQ(
	    (long)uk_allocpool_take_batch(p, objs, XCPU_BATCH),
	    (long)XCPU_BATCH);

	/* Re-bind to a foreign owner: the whole batch is staged on the
	 * ingress list in one go.
	 */
	UK_TEST_EXPECT_SNUM_EQ(uk_allocpool_set_owner(p, FAKE_REMOTE_OWNER), 0);
#if CONFIG_LIBUKLOCKSTAT
	{
		UK_TEST_EXPECT_SNUM_EQ(
		    uk_lockstat_read(UK_LS_ALLOCPOOL_XCPU, &before), 0);
		uk_allocpool_return_batch(p, objs, XCPU_BATCH);
		UK_TEST_EXPECT_SNUM_EQ(
		    uk_lockstat_read(UK_LS_ALLOCPOOL_XCPU, &after), 0);
		/* Whole batch, one lock. The per-object loop this
		 * replaces took XCPU_BATCH acquisitions here.
		 */
		UK_TEST_EXPECT_SNUM_EQ((long)(after.acq - before.acq), 1);
	}
#else  /* !CONFIG_LIBUKLOCKSTAT */
	uk_allocpool_return_batch(p, objs, XCPU_BATCH);
#endif /* !CONFIG_LIBUKLOCKSTAT */
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)uk_allocpool_maxcount(p));

	/* Owner re-bind and drain: every object comes back exactly
	 * once. (The drain prepends the staged list onto the owner's
	 * LIFO list as a block, so a batch returns in staging order;
	 * check the set, not the order.)
	 */
	UK_TEST_EXPECT_SNUM_EQ(uk_allocpool_set_owner(p, self), 0);
	UK_TEST_EXPECT_SNUM_EQ(
	    (long)uk_allocpool_take_batch(p, taken, XCPU_BATCH),
	    (long)XCPU_BATCH);
	for (i = 0; i < XCPU_BATCH; i++) {
		for (j = 0; j < XCPU_BATCH; j++)
			if (taken[i] == objs[j])
				objs[j] = NULL; /* consume, no re-use */
		UK_TEST_EXPECT_NOT_NULL(taken[i]);
	}
	for (i = 0; i < XCPU_BATCH; i++)
		UK_TEST_EXPECT_NULL(objs[i]); /* all consumed once */
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)(uk_allocpool_maxcount(p) - XCPU_BATCH));

#if CONFIG_LIBUKLOCKSTAT
	/* Re-stage the same objects one by one: one acquisition each,
	 * proving the batch case above is really the batching.
	 */
	UK_TEST_EXPECT_SNUM_EQ(uk_allocpool_set_owner(p, FAKE_REMOTE_OWNER), 0);
	{
		UK_TEST_EXPECT_SNUM_EQ(
		    uk_lockstat_read(UK_LS_ALLOCPOOL_XCPU, &before), 0);
		for (i = 0; i < XCPU_BATCH; i++)
			uk_allocpool_return(p, taken[i]);
		UK_TEST_EXPECT_SNUM_EQ(
		    uk_lockstat_read(UK_LS_ALLOCPOOL_XCPU, &after), 0);
		UK_TEST_EXPECT_SNUM_EQ((long)(after.acq - before.acq),
				       (long)XCPU_BATCH);
	}
	/* The owner drain takes the ingress lock at least once. */
	UK_TEST_EXPECT_SNUM_EQ(uk_allocpool_set_owner(p, self), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_lockstat_read(UK_LS_ALLOCPOOL_XCPU, &before),
			       0);
	UK_TEST_EXPECT_SNUM_EQ(
	    (long)uk_allocpool_take_batch(p, taken, XCPU_BATCH),
	    (long)XCPU_BATCH);
	UK_TEST_EXPECT_SNUM_EQ(uk_lockstat_read(UK_LS_ALLOCPOOL_XCPU, &after),
			       0);
	UK_TEST_EXPECT_SNUM_GE((long)(after.acq - before.acq), 1);
#endif /* CONFIG_LIBUKLOCKSTAT */
	/* Put the objects back one last time: on the common tail
	 * taken[] holds them in both configurations.
	 */
	uk_allocpool_return_batch(p, taken, XCPU_BATCH);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_allocpool_availcount(p),
			       (long)uk_allocpool_maxcount(p));
}
#endif /* CONFIG_HAVE_SMP */

#define CHURN_OBJS 32
#define CHURN_OBJ_LEN 2048
static char churn_arena[CHURN_OBJS * CHURN_OBJ_LEN + 4096] __align(4096);

UK_TESTCASE(ukallocpool, test_churn_bench)
{
	struct uk_allocpool *p;
	struct uk_alloc *da, *buddy = NULL, *iter;
	__nsec pool_ns, def_ns, buddy_ns = 0;
	unsigned long i;
	void *obj;

	p = uk_allocpool_init(churn_arena, sizeof(churn_arena), CHURN_OBJ_LEN,
			      TEST_OBJ_ALIGN);
	UK_TEST_EXPECT_NOT_NULL(p);

	/* Warm up both allocators */
	obj = uk_allocpool_take(p);
	UK_TEST_EXPECT_NOT_NULL(obj);
	uk_allocpool_return(p, obj);
	da = uk_alloc_get_default();
	obj = uk_malloc(da, CHURN_OBJ_LEN);
	UK_TEST_EXPECT_NOT_NULL(obj);
	uk_free(da, obj);

	/* Find the page-backed buddy allocator family for continuity
	 * with the pre-mimalloc baseline of this benchmark: the default
	 * allocator switched to mimalloc on this base. [Ticket 30f5e4b2de]
	 */
	uk_alloc_foreach(iter) if (iter->palloc != NULL)
	{
		buddy = iter;
		break;
	}

	obj = uk_allocpool_take(p);
	UK_TEST_EXPECT_NOT_NULL(obj);
	pool_ns = ukplat_monotonic_clock();
	for (i = 0; i < 100000; i++) {
		obj = uk_allocpool_take(p);
		uk_allocpool_return(p, obj);
	}
	pool_ns = ukplat_monotonic_clock() - pool_ns;

	obj = uk_malloc(da, CHURN_OBJ_LEN);
	UK_TEST_EXPECT_NOT_NULL(obj);
	def_ns = ukplat_monotonic_clock();
	for (i = 0; i < 100000; i++) {
		uk_free(da, obj);
		obj = uk_malloc(da, CHURN_OBJ_LEN);
		UK_ASSERT(obj);
	}
	def_ns = ukplat_monotonic_clock() - def_ns;
	uk_free(da, obj);

	if (buddy) {
		obj = uk_malloc_ifpages(buddy, CHURN_OBJ_LEN);
		UK_TEST_EXPECT_NOT_NULL(obj);
		buddy_ns = ukplat_monotonic_clock();
		for (i = 0; i < 100000; i++) {
			uk_free_ifpages(buddy, obj);
			obj = uk_malloc_ifpages(buddy, CHURN_OBJ_LEN);
			UK_ASSERT(obj);
		}
		buddy_ns = ukplat_monotonic_clock() - buddy_ns;
		uk_free_ifpages(buddy, obj);
	}

	uk_pr_info("ukallocpool churn: 100000 alloc+free pairs: pool %"__PRInsec
		   " ns, default allocator %"__PRInsec
		   " ns, buddy family %"__PRInsec
		   " ns\n",
		   pool_ns, def_ns, buddy_ns);

	/* The per-queue pool fast path must be cheaper than the shared
	 * default allocator. The gap is large enough to be robust on
	 * QEMU.
	 */
	UK_TEST_EXPECT_SNUM_LT((long)pool_ns, (long)def_ns);
	if (buddy)
		UK_TEST_EXPECT_SNUM_LT((long)pool_ns, (long)buddy_ns);
}

uk_testsuite_register(ukallocpool, NULL);
