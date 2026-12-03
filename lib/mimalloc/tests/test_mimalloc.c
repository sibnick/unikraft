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
#include <uk/sched.h>
#include <uk/test.h>
#include <uk/thread.h>
#include <uk/wait.h>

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


/*
 * Thread-exit heap-growth measurement [Ticket 26eb5c4d50]
 *
 * Spawns short-lived threads that do a handful of mixed-size
 * allocations (mode 1 adds one page through the forwarded page path),
 * free everything they took, and exit. Whatever the early heap keeps
 * after each round therefore belongs to the orphaned per-thread
 * mimalloc heap, not to live objects: with no uk_thread exit hook
 * wired, _mi_prim_thread_done_auto_done() is a no-op, thread ids are
 * vended from a monotonic counter and never reused, heaps are never
 * abandoned, and the segments they pulled from the early heap can
 * never be reclaimed. The INFO rows are the growth curve; the
 * exhaustion probe (dedicated build, CONFIG_LIBMIMALLOC_TEST_EXHAUST)
 * finds the ceiling and the failure mode.
 */

struct uk_mi_churn_ctx {
	volatile unsigned long done;	/* worker finished its work */
	volatile unsigned long reaped;	/* scheduler GC released it */
	volatile int allocfail;		/* worker-side allocation failure */
	int mode;			/* 0: objects, 1: objects + palloc */
	struct uk_waitq wq;		/* worker -> parent hand-off */
};

/*
 * Runs on the scheduler's idle thread when the exited worker is
 * garbage-collected (uk_sched_thread_gc): the point where its stack,
 * TLS and thread struct are back in the heap. The parent must be
 * blocked for the idle thread to get scheduled, so the wait below is
 * a real sleep, not a yield loop.
 */
static void uk_mi_churn_gc(struct uk_thread *t, void *argp)
{
	struct uk_mi_churn_ctx *ctx = argp;

	__atomic_add_fetch(&ctx->reaped, 1UL, __ATOMIC_RELEASE);
	uk_waitq_wake_up_one(&ctx->wq);
}

static void __noreturn uk_mi_churn_worker(void *argp)
{
	struct uk_mi_churn_ctx *ctx = argp;
	struct uk_alloc *a = uk_alloc_get_default();
	static const __sz szs[4] = { 16, 128, 1024, 4096 };
	void *p[4];
	void *pg = __NULL;
	unsigned int i;

	for (i = 0; i < 4; i++) {
		p[i] = uk_malloc(a, szs[i]);
		if (unlikely(!p[i])) {
			p[i] = __NULL;
			__atomic_add_fetch(&ctx->allocfail, 1,
					   __ATOMIC_RELAXED);
			continue;
		}
		memset(p[i], 0x5A, szs[i]);
	}
	if (ctx->mode == 1) {
		pg = uk_palloc(a, 1);
		if (unlikely(!pg))
			__atomic_add_fetch(&ctx->allocfail, 1,
					   __ATOMIC_RELAXED);
		else
			memset(pg, 0x3C, __PAGE_SIZE);
	}

	/* Everything comes back before the thread leaves */
	if (pg)
		uk_pfree(a, pg, 1);
	for (i = 0; i < 4; i++)
		if (p[i])
			uk_free(a, p[i]);

	__atomic_add_fetch(&ctx->done, 1UL, __ATOMIC_RELEASE);
	uk_sched_thread_exit2(uk_mi_churn_gc, ctx);
}

/*
 * Spawn one short-lived worker and wait until the scheduler has
 * released it (dtor ran: stack and TLS are back in the heap). Returns
 * 0 on a clean exit, 1 if the worker hit allocation failures,
 * -ENOMEM if the thread could not be created, -ETIMEDOUT otherwise.
 */
static int uk_mi_spawn_exit_once(int mode)
{
	static struct uk_mi_churn_ctx ctx;
	struct uk_sched *s = uk_sched_current();
	struct uk_thread *t;
	__nsec deadline;

	if (!s)
		return -ENOTSUP;
	ctx.done = 0;
	ctx.reaped = 0;
	ctx.allocfail = 0;
	ctx.mode = mode;
	uk_waitq_init(&ctx.wq);

	t = uk_sched_thread_create_fn1(s, uk_mi_churn_worker, &ctx,
				       16 * (__sz)__PAGE_SIZE, 0,
				       false /* uktls */, false /* ectx */,
				       "mi_churn", &ctx, NULL);
	if (unlikely(!t))
		return -ENOMEM;

	/* Absolute deadline: 30 s from now */
	deadline = ukplat_monotonic_clock() + 30 * (__nsec)1000000000LL;
	uk_waitq_wait_event_deadline(&ctx.wq,
		__atomic_load_n(&ctx.reaped, __ATOMIC_ACQUIRE) != 0,
		deadline);
	if (__atomic_load_n(&ctx.reaped, __ATOMIC_ACQUIRE) == 0)
		return -ETIMEDOUT;
	return ctx.allocfail ? 1 : 0;
}

#if CONFIG_LIBMIMALLOC_TEST_EXHAUST
/*
 * Destructive ceiling probe [Ticket 26eb5c4d50]: churn tiny-object
 * threads until the early heap can no longer supply segments, record
 * the first failure and what the kernel can still do afterwards. Run
 * alone on a dedicated image.
 */
UK_TESTCASE(mimalloc, test_thread_exit_exhaust)
{
	struct uk_alloc *early = uk_mimalloc_early_heap();
	struct uk_alloc *a = uk_alloc_get_default();
	struct uk_mimalloc_stats st;
	unsigned long long avail0, avail;
	unsigned int made = 0, failat = 0, fails_after = 0;
	void *p;
	int rc;

	UK_TEST_EXPECT(early != __NULL);
	if (!early)
		return;

	uk_mimalloc_stats(&st);
	avail0 = (unsigned long long)uk_alloc_pavailmem(early);
	uk_pr_info("uktest:mimalloc exhaust: start avail=%lluMiB seg_alloc=%llu (big=%llu) tids=%llu mi_threads=%llu\n",
		   avail0 >> 8,
		   (unsigned long long)st.seg_alloc_cnt,
		   (unsigned long long)st.seg_alloc_big,
		   (unsigned long long)st.tid_vended,
		   (unsigned long long)st.mi_threads);

	while (made < 2048) {
		rc = uk_mi_spawn_exit_once(0);
		if (rc < 0) {
			uk_pr_info("uktest:mimalloc exhaust: create/reap rc=%d after %u exits\n",
				   rc, made);
			break;
		}
		made++;
		if (rc > 0) {
			if (!failat) {
				failat = made;
				uk_pr_info("uktest:mimalloc exhaust: FIRST worker allocation failure at exit #%u\n",
					   made);
			}
			fails_after++;
			if (fails_after >= 10)
				break;
		}
		if (made % 10 == 0) {
			uk_mimalloc_stats(&st);
			avail = (unsigned long long)uk_alloc_pavailmem(early);
			uk_pr_info("uktest:mimalloc exhaust: exits=%u avail=%lluMiB tids=%llu mi_threads=%llu\n",
				   made, avail >> 8,
				   (unsigned long long)st.tid_vended,
				   (unsigned long long)st.mi_threads);
		}
	}
	uk_mimalloc_stats(&st);
	avail = (unsigned long long)uk_alloc_pavailmem(early);
	uk_pr_info("uktest:mimalloc exhaust: stop exits=%u first_fail_at=%u avail=%lluMiB seg_alloc=%llu (big=%llu) seg_free=%llu tids=%llu mi_threads=%llu\n",
		   made, failat, avail >> 8,
		   (unsigned long long)st.seg_alloc_cnt,
		   (unsigned long long)st.seg_alloc_big,
		   (unsigned long long)st.seg_free_cnt,
		   (unsigned long long)st.tid_vended,
		   (unsigned long long)st.mi_threads);

	/* Post-mortem: is the still-running kernel degraded or dead? */
	p = uk_malloc(a, 64);
	uk_pr_info("uktest:mimalloc exhaust: post-exhaustion 64B uk_malloc: %s\n",
		   p ? "OK" : "FAILED");
	uk_free(a, p);
	p = uk_palloc(a, 1);
	uk_pr_info("uktest:mimalloc exhaust: post-exhaustion 1-page uk_palloc: %s\n",
		   p ? "OK" : "FAILED");
	if (p)
		uk_pfree(a, p, 1);
	UK_TEST_EXPECT(made > 0);
}
#endif /* CONFIG_LIBMIMALLOC_TEST_EXHAUST */

UK_TESTCASE(mimalloc, test_thread_exit_growth)
{
	static const unsigned int ladder[] = { 10, 50, 100, 250 };
	struct uk_alloc *early = uk_mimalloc_early_heap();
	struct uk_mimalloc_stats st;
	unsigned long long avail0, avail, seg_pages, seg_mib;
	unsigned int mode, li, made, prev;
	int rc;

	UK_TEST_EXPECT(early != __NULL);
	if (!early)
		return;
	UK_TEST_EXPECT(uk_sched_current() != __NULL);
	if (!uk_sched_current())
		return;

	uk_mimalloc_stats(&st);
	avail0 = (unsigned long long)uk_alloc_pavailmem(early);
	uk_pr_info("uktest:mimalloc growth: baseline avail=%lluMiB seg_alloc=%llu (big=%llu) pages=%llu seg_free=%llu tids=%llu mi_threads=%llu\n",
		   avail0 >> 8,
		   (unsigned long long)st.seg_alloc_cnt,
		   (unsigned long long)st.seg_alloc_big,
		   (unsigned long long)st.seg_alloc_pages >> 8,
		   (unsigned long long)st.seg_free_cnt,
		   (unsigned long long)st.tid_vended,
		   (unsigned long long)st.mi_threads);

	for (mode = 0; mode < 2; mode++) {
		made = 0;
		for (li = 0; li < ARRAY_SIZE(ladder); li++) {
			prev = made;
			while (made < ladder[li]) {
				rc = uk_mi_spawn_exit_once(mode);
				if (rc < 0) {
					uk_pr_info("uktest:mimalloc growth: mode=%u spawn/reap failed rc=%d at exit #%u, stopping\n",
						   mode, rc, made + 1);
					break;
				}
				if (rc > 0) {
					uk_pr_info("uktest:mimalloc growth: mode=%u worker allocation failure at exit #%u, stopping\n",
						   mode, made + 1);
					made++;
					break;
				}
				made++;
			}
			uk_mimalloc_stats(&st);
			avail = (unsigned long long)uk_alloc_pavailmem(early);
			seg_pages = (unsigned long long)st.seg_alloc_pages;
			seg_mib = (seg_pages -
				   (unsigned long long)st.seg_free_pages) >> 8;
			uk_pr_info("uktest:mimalloc growth: mode=%u exits=%u (this step +%u) avail=%lluMiB (d=%lldMiB) seg_net=%lluMiB tids=%llu mi_threads=%llu\n",
				   mode, made, made - prev, avail >> 8,
				   ((long long)avail - (long long)avail0) >> 8,
				   seg_mib,
				   (unsigned long long)st.tid_vended,
				   (unsigned long long)st.mi_threads);
			if (made < ladder[li])
				break;	/* stopped early: heap exhausted */
		}
	}
	/* The case measures; it only asserts the plumbing ran. */
	UK_TEST_EXPECT(made > 0);
}


uk_testsuite_register(mimalloc, NULL);
