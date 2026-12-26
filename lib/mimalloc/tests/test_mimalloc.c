/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 */

/*
 * mimalloc frontend tests [Ticket 26eb5c4d50]
 *
 * Registered in the late inittab via uk_testsuite_register(): the
 * default allocator switch has happened by then, so uk_alloc_get_
 * default() is the mimalloc frontend and TLS is live.
 */

#include <string.h>

#include <uk/config.h>
#include <uk/alloc.h>
#include <uk/arch/limits.h>
#include <uk/arch/types.h>
#include <uk/mimalloc.h>
#include <uk/plat/time.h>
#include <uk/print.h>
#include <uk/test.h>

#include <mimalloc.h>

UK_TESTCASE(mimalloc, test_frontend_is_default)
{
	UK_TEST_EXPECT(uk_mimalloc_get() != __NULL);
	UK_TEST_EXPECT(uk_alloc_get_default() == uk_mimalloc_get());
}

UK_TESTCASE(mimalloc, test_uk_alloc_churn)
{
	struct uk_alloc *a = uk_alloc_get_default();
	void *p[64];
	int i, round;
	__sz sz;

	for (round = 0; round < 16; round++) {
		for (i = 0; i < 64; i++) {
			sz = (__sz)(8 + ((i * 37 + round * 11) % 4000));
			p[i] = uk_malloc(a, sz);
			UK_TEST_EXPECT(p[i] != __NULL);
			if (p[i])
				memset(p[i], 0xA5 + i, sz);
		}
		for (i = 0; i < 64; i++) {
			sz = (__sz)(8 + ((i * 37 + round * 11) % 4000));
			if (p[i]) {
				unsigned char *b = p[i];

				UK_TEST_EXPECT(b[sz - 1] ==
					   (unsigned char)(0xA5 + i));
				uk_free(a, p[i]);
			}
		}
	}
}

UK_TESTCASE(mimalloc, test_calloc_zeroed)
{
	struct uk_alloc *a = uk_alloc_get_default();
	unsigned char *p;
	unsigned int i;

	p = uk_zalloc(a, 4096);
	UK_TEST_EXPECT(p != __NULL);
	if (!p)
		return;
	for (i = 0; i < 4096; i++) {
		if (p[i] != 0) {
			UK_TEST_EXPECT(p[i] == 0);	/* report once */
			break;
		}
	}
	uk_free(a, p);
}

UK_TESTCASE(mimalloc, test_realloc_preserves_content)
{
	struct uk_alloc *a = uk_alloc_get_default();
	char *p;
	int i;

	p = uk_malloc(a, 100);
	UK_TEST_EXPECT(p != __NULL);
	if (!p)
		return;
	for (i = 0; i < 100; i++)
		p[i] = (char)(i ^ 0x5A);

	p = uk_realloc(a, p, 4000);
	UK_TEST_EXPECT(p != __NULL);
	if (!p)
		return;
	for (i = 0; i < 100; i++)
		UK_TEST_EXPECT(p[i] == (char)(i ^ 0x5A));
	for (i = 0; i < 4000; i++)
		p[i] = (char)i;	/* writable up to the new size */
	uk_free(a, p);
}

UK_TESTCASE(mimalloc, test_memalign_paths)
{
	struct uk_alloc *a = uk_alloc_get_default();
	void *p;

	/* Natural-alignment path stays in the mimalloc tier */
	p = uk_memalign(a, 16, 128);
	UK_TEST_EXPECT(p != __NULL);
	UK_TEST_EXPECT(((__uptr)p & 15) == 0);
	uk_free(a, p);

	/* Above-natural alignment is served by the early heap */
	p = uk_memalign(a, 4096, 300000);
	UK_TEST_EXPECT(p != __NULL);
	UK_TEST_EXPECT(((__uptr)p & 4095) == 0);
	uk_free(a, p);	/* untagged free routes to the early heap */
}

UK_TESTCASE(mimalloc, test_page_interface_forwards)
{
	struct uk_alloc *a = uk_alloc_get_default();
	void *p;

	p = uk_palloc(a, 2);
	UK_TEST_EXPECT(p != __NULL);
	if (!p)
		return;
	memset(p, 1, 2 * __PAGE_SIZE);	/* early heap: mapped RW */
	UK_TEST_EXPECT(uk_alloc_pavailmem(a) > 0);
	uk_pfree(a, p, 2);
}

UK_TESTCASE(mimalloc, test_remote_free)
{
	/* Cross-heap free exercises mimalloc's built-in lock-free
	 * remote-free path (xheap push on the owner heap): allocation
	 * comes from a fresh heap, the free comes from this thread's
	 * default heap. [Ticket 26eb5c4d50] */
	mi_heap_t *h = mi_heap_new();
	void *p[32];
	int i;

	UK_TEST_EXPECT(h != __NULL);
	if (!h)
		return;
	for (i = 0; i < 32; i++) {
		p[i] = mi_heap_malloc(h, 48 + 8 * i);
		UK_TEST_EXPECT(p[i] != __NULL);
	}
	for (i = 0; i < 32; i++)
		mi_free(p[i]);		/* remote free into h */
	mi_heap_collect(mi_heap_get_default(), true);
	mi_heap_delete(h);
}

UK_TESTCASE(mimalloc, test_isr_free_deferral)
{
	/* Simulates the ISR contract: free through the deferring entry
	 * point, then drain by doing any frontend operation. */
	struct uk_alloc *a = uk_alloc_get_default();
	void *p = uk_malloc(a, 256);

	UK_TEST_EXPECT(p != __NULL);
	if (!p)
		return;
	uk_mimalloc_isr_free(p);	/* pushed, not freed */
	uk_mimalloc_isr_malloc(64);	/* thread-side: does not drain */
	uk_free(a, uk_malloc(a, 8));	/* alloc path drains the ring */
}

#if CONFIG_LIBUKALLOCBBUDDY
UK_TESTCASE(mimalloc, test_churn_bench)
{
	/* Microbench: same-size small-object churn on the two tiers,
	 * reported for the Phase 1 record. [Ticket 26eb5c4d50] */
	struct uk_alloc *mi = uk_mimalloc_get();
	struct uk_alloc *bb = uk_mimalloc_early_heap();
	void *p[1000];
	unsigned int i, reps;
	__nsec t0, t1;
	unsigned int n = sizeof(p) / sizeof(p[0]);

	/* warm-up */
	for (i = 0; i < n; i++)
		p[i] = uk_malloc(mi, 96);
	for (i = 0; i < n; i++)
		uk_free(mi, p[i]);

	t0 = ukplat_monotonic_clock();
	for (reps = 0; reps < 100; reps++) {
		for (i = 0; i < n; i++)
			p[i] = uk_malloc(mi, 96);
		for (i = 0; i < n; i++)
			uk_free(mi, p[i]);
	}
	t1 = ukplat_monotonic_clock();
	uk_pr_info("uktest:mimalloc bench: %u B churn mimalloc: %lld ns/op\n",
		   96u, (long long)(t1 - t0) / (100LL * n * 2));

	t0 = ukplat_monotonic_clock();
	for (reps = 0; reps < 10; reps++) {
		for (i = 0; i < n; i++)
			p[i] = uk_malloc(bb, 96);
		for (i = 0; i < n; i++)
			uk_free(bb, p[i]);
	}
	t1 = ukplat_monotonic_clock();
	uk_pr_info("uktest:mimalloc bench: %u B churn bbuddy(ifpages): %lld ns/op\n",
		   96u, (long long)(t1 - t0) / (10LL * n * 2));
}
#endif /* CONFIG_LIBUKALLOCBBUDDY */

uk_testsuite_register(mimalloc, NULL);
