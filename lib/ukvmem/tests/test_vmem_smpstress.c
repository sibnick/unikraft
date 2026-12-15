/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Multi-core TLB-shootdown & concurrent VMA/frame-reuse stress gate
 * [Ticket c856f2497b, Track B.0].
 *
 * Every case here is a mutation test for one edge of the fix12 TLB
 * coherence lineage (see wiki "SMP Lock Order" section 3):
 *
 *   test_1 - a PRESENT-BIT invalidation on one CPU MUST make a pinned
 *            reader on another CPU fault: the writer unmaps a live, warm
 *            page, holds it unmapped, then remaps it. uk_vma_unmap()/
 *            uk_vma_map() clear and re-set PTE present bits and bump the
 *            shootdown generation, so a remote reader whose fence epoch
 *            advanced must walk into a non-present PTE (suppressed probe
 *            -> fault counted). Probe successes in the window strictly
 *            after uk_vma_unmap() returned - it only returns once the
 *            shootdown completed - are stale remote TLB entries: the
 *            uk_paging_tlb_shootdown()/epoch-fence failure modes, incl.
 *            the IPI-ack-before-flush bug. Attribute flips are NOT a
 *            valid invalidation witness here: this x86_64 PAL encodes
 *            PROT_NONE as present+NX+!RW (plat/native pt.c never clears
 *            PRESENT on attr change) and ring 0 - the only ring in a
 *            libOS - ignores PTE.R/W for data, so data reads survive
 *            uk_vma_set_attr(PROT_NONE) by hardware design. Only the
 *            present bit invalidates data accesses.
 *
 *   test_2 - REPLACE (MAP_FIXED-style) churn: a reader holding a stale
 *            PTE keeps reading the OLD (possibly freed & reused) frame
 *            while the writer already repopulated a fresh one. Caught
 *            through an odd/even seqlock: the churner marks `seq` odd
 *            across the REPLACE+fill window and publishes the round's
 *            even stamp (word0 filled LAST) only when done; a reader
 *            judges a sample iff seq is even and unchanged around it,
 *            and then word0 MUST carry that round's pattern.
 *
 *   test_3 - frame-reuse poisoning. Owner CPU: canary-fill, munmap, then
 *            immediately probe_rw the range: it MUST fault (a surviving
 *            RW entry is a direct shootdown failure - 3a). Concurrently
 *            fresh anonymous regions over the recycled frames must come
 *            back zero-filled: a free that raced ahead of the remote
 *            flush lets stale-entry writes land in the recycled frame
 *            and the zero check sees non-zero bytes (3b). ukfallocbuddy
 *            FREELIST_SANITY is the backstop for the freelist itself.
 *
 *   test_4 - halted-CPU epoch opt-out (fix12): the test_1 witness with
 *            the reader halting (1 ms sleeps) in and out of every
 *            shootdown window. A CPU that opted out of the epoch gate at
 *            halt and failed to re-fence on wake serves stale
 *            translations - success in a NONE window on the halting CPU.
 *
 *   test_5 - the B.0 soak: all churn patterns concurrently on every
 *            started CPU for CONFIG_LIBUKVMEM_TEST_SOAK_SECS seconds;
 *            0 (default) skips. The Track B entry gate runs it at 3600
 *            on -smp 8 with CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY=y.
 *            (test_3's own window is inherently local-CPU: this suite
 *            pins the CROSS-CPU edges; jitprobe stays the host-ELF twin.)
 *
 * Coherence contract: this kernel invalidates remote TLBs lazily - an
 * invalidation bumps a generation and every CPU applies it at its next
 * fence point (schedule / syscall / halt; see wiki "SMP Lock Order"
 * section 3). A witness that never reaches a fence point serving stale
 * translations is THEREFORE LEGAL, not a bug. Every sampling loop here
 * yields via uk_sched_yield() (schedule = self-fence) before each probe, and
 * judges only samples whose guard state (state + phase seq) read identically
 * around the fenced access: a stale entry surviving a FENCE is then, and only
 * then, a fix12 regression. Under CONFIG_LIBUKTEST_FAILFAST any
 * violation trips the first-failure marker, so the serial-grep verdict
 * is exact.
 *
 * Cases skip cleanly on single-scheduler images (like the schedcoop
 * suite); the gate boots -smp 8.
 */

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

#define SS_PAGE UK_PAGING_PAGE_SIZE
#define SS_MS(x) ((__nsec)(x) * 1000000LL)
#define SS_ROUNDS 64 /* bounded cases */
#define SS_PROBE_LEN 64
#define SS_PAT(r) (((r) % 251UL) + 1) /* distinct byte per round */

/* One witness block per churn region; cache-line spaced so the sampling
 * loops do not ping-pong lines.
 */
struct ss_pair {
	volatile unsigned long seq;   /* odd = update in flight */
	volatile unsigned long state; /* SS_RW / SS_NONE */
#define SS_RW 0UL
#define SS_NONE 1UL
#define SS_FLIP 2UL		       /* attribute flip in flight: unjudged */
	volatile unsigned long faults; /* suppressed faults */
	volatile unsigned long ok_reads;   /* successful samples */
	volatile unsigned long rounds;	   /* churner cycles completed */
	volatile unsigned long epoch;	   /* bumped BEFORE every state store */
	volatile unsigned long v_none;	   /* judged readable in NONE */
	volatile unsigned long v_spur;	   /* judged faulted in RW */
	volatile unsigned long v_pat;	   /* judged stale content */
	volatile unsigned long d_flip;	   /* discard: b==FLIP */
	volatile unsigned long d_epoch;	   /* discard: e1!=e2 */
	volatile unsigned long d_pte;	   /* ground-truth PTE != published */
	volatile unsigned long d_state;	   /* discard: a!=b */
	volatile unsigned long d_seq;	   /* discard: seq1!=seq2 */
	volatile unsigned long samples;	   /* total guard windows opened */
	volatile unsigned long violations; /* invariant breaches */
	volatile int quit;
};

static struct ss_pair ss_pairs[8] __align(64);

#if CONFIG_ARCH_X86_64
/* Read one byte of a frame through the direct map (kernel mapping:
 * established once, never torn down, so never stale). -1 if invalid.
 */
static int ss_dm_byte(unsigned long pa)
{
	if (pa == ~0UL || (pa & 1))
		return -1;
	return *(volatile unsigned char *)(uintptr_t)
	    pgarch_directmap_paddr_to_vaddr(pa);
}

/* Resolve the LEAF translation for vaddr without trusting any cached
 * walk: every table slot is fetched through the direct map (kernel
 * mapping, established once, never torn down, so its TLB entry can
 * never be stale), using raw x86-64 level constants. Returns the leaf
 * frame paddr (+1 if huge, ~0 if not present).
 */
static unsigned long ss_walk_abs(struct uk_pagetable *pt, __vaddr_t va)
{
	unsigned long e = (unsigned long)pt->pt._pbase;
	int lvl;

	for (lvl = 3; lvl >= 0; lvl--) {
		__vaddr_t slot = pgarch_directmap_paddr_to_vaddr(
		    (e & 0x000ffffffffff000ULL) +
		    (__paddr_t)(((va >> (12 + 9 * lvl)) & 0x1FF) << 3));
		unsigned long v = *(volatile const unsigned long *)slot;

		if (!(v & 1ULL)) /* present */
			return ~0UL;
		if (lvl > 0 && (v & 0x80ULL)) /* PS: huge page */
			return (v & 0x000fffffffe00000ULL) +
			       (va & ((1UL << (12 + 9 * lvl)) - 1)) + 1;
		e = v;
	}
	return e & 0x000ffffffffff000ULL;
}
#endif /* CONFIG_ARCH_X86_64 */

/* Pacing for poll loops. uk_thread_block_timeout() marks the caller
 * blocked and arms the deadline, but it does NOT invoke schedule():
 * the switch lands at the next scheduler entry (yield, blocking lock,
 * idle loop). A poll that only calls block_timeout keeps running at
 * full speed and starves every thread queued on THIS CPU (observed:
 * cpu0-pinned churners never ran once in a 30 s soak). Yield first so
 * the queue drains, then let the deadline actually rest the CPU.
 */
static void ss_poll_pause(__nsec ns)
{
	uk_sched_yield();
	uk_thread_block_timeout(uk_thread_current(), ns);
}

static unsigned long ss_ncpu;

static void ss_scan_cpus(void)
{
	struct uk_sched *x;

	ss_ncpu = 0;
	for (x = uk_sched_head; x; x = x->next)
		if (x->is_started && x->cpu_id >= 0)
			ss_ncpu++;
}

static struct uk_sched *ss_sched_cpu(unsigned int cpu)
{
	struct uk_sched *x;

	for (x = uk_sched_head; x; x = x->next)
		if (x->is_started && x->cpu_id == (int)cpu)
			return x;
	return NULL;
}

/* Fault-suppressed readability probe: 1 iff [vaddr, +len) read clean. */
/* Guarded one-byte content read: the ONLY safe way to sample content
 * of a churning mapping. A plain load there races the churner's unmap
 * and a kernel-mode fault on a vanished mapping is fatal by design
 * (unhandled #PF -> die): witnessed in the 1 h acceptance run at
 * t=2105 s.
 */
static int ss_read_byte(__vaddr_t vaddr, unsigned char *out)
{
	return uk_nofault_memcpy((char *)out, (const char *)(uintptr_t)vaddr, 1,
				 0) == 1;
}

static int ss_readable(__vaddr_t vaddr, __sz len)
{
	return uk_nofault_probe_r(vaddr, len, 0) == len;
}

/* Failure breadcrumb: the -EPERM map failures happen when the VADDR_ANY
 * allocation cursor lands adjacent to a non-mergeable VMA (heap/boot
 * reservations); dumping the layout identifies the blocking neighbor.
 */
static void __maybe_unused ss_dump_vas(struct uk_vas *vas, const char *why)
{
	struct uk_vma *vma;

	uk_pr_err("ukvmem_smpstress: VMA layout (%s):\n", why);
	uk_list_for_each_entry(vma, &vas->vma_list, vma_list) uk_pr_err(
	    "  [0x%016lx-0x%016lx] %s\n", (unsigned long)vma->start,
	    (unsigned long)vma->end, vma->name ? vma->name : "(anon)");
}

/* Fixed safe arena for test regions. Thread stacks are themselves VMAs
 * bumped upward from the ukvmem VADDR_ANY base (0x1000000000) by
 * whichever CPU first runs a new thread: any slot computed from the
 * CURRENT layout can race with that stack cursor (observed -EEXIST when
 * a churner's stack materialized over the slot just computed, -EPERM
 * when one landed flush against it). Place at a fixed high base the
 * cursor cannot reach within any realistic run, with a one-page hole
 * around every region (no adjacency => no merge attempt), and verify
 * free against the current layout anyway.
 */
#define SS_TEST_BASE 0x0000600000000000ULL

static __vaddr_t ss_find_slot(struct uk_vas *vas, __sz len)
{
	struct uk_vma *vma;
	__vaddr_t va = SS_TEST_BASE;
	int collision;

	do {
		collision = 0;
		uk_list_for_each_entry(vma, &vas->vma_list, vma_list)
		{
			if (va + len + SS_PAGE > vma->start &&
			    va < vma->end + SS_PAGE) {
				va =
				    UK_PAGING_PAGE_ALIGN_UP(vma->end) + SS_PAGE;
				collision = 1;
				break;
			}
		}
	} while (collision);

	return va;
}

/* Fill the whole page with the round pattern; word0 LAST so an even
 * seq publication implies word0 == SS_PAT(round).
 */
static void ss_fill(__vaddr_t va, unsigned long r)
{
	volatile unsigned char *b = (volatile unsigned char *)va;
	unsigned int i;
	unsigned char pat = (unsigned char)SS_PAT(r);

	for (i = sizeof(unsigned long); i < SS_PAGE; i++)
		b[i] = pat;
	for (i = 0; i < sizeof(unsigned long); i++)
		((volatile unsigned char *)&b[0])[i] = pat;
	(void)r;
}

static unsigned char ss_expect_pat(unsigned long seq)
{
	return (unsigned char)SS_PAT(seq / 2);
}

/* --- mprotect-cross witness (test_1, test_4, soak churn half) --------------
 */
struct ss_mpr {
	struct uk_vas *vas;
	__vaddr_t va;
	struct ss_pair *p;
	unsigned int reader_cpu;
	unsigned int halt_ms; /* reader sleep per sample (0: hot spin) */
	volatile int ready;
};

static void __noreturn ss_mpr_reader(void *arg)
{
	struct ss_mpr *w = arg;
	struct ss_pair *p = w->p;
	unsigned long a, b, sa, sb;
	int rc;

	uk_store_n(&w->ready, 1);
	while (!uk_load_n(&p->quit)) {
		if (w->halt_ms)
			ss_poll_pause(SS_MS(w->halt_ms));
		b = uk_load_n(&p->state);
		sb = uk_load_n(&p->seq);
		/* uk_sched_yield() = TLB self-fence: apply the pending
		 * invalidation generation before the probe below.
		 */
		uk_sched_yield();
		rc = ss_readable(w->va, SS_PROBE_LEN);
		a = uk_load_n(&p->state);
		sa = uk_load_n(&p->seq);
		if (a != b || sa != sb || a == SS_FLIP)
			continue; /* window crossed a flip: unjudged */
		if (a == SS_NONE && rc)
			uk_inc(&p->violations); /* stale live mapping */
		else if (a == SS_NONE)
			uk_inc(&p->faults);
		else if (!rc)
			uk_inc(&p->violations); /* spurious fault in RW */
		else
			uk_inc(&p->ok_reads);
	}
	uk_thread_exit();
}

static int ss_mpr_run(struct ss_mpr *w, unsigned int rounds,
		      unsigned int halt_ms)
{
	struct uk_thread *rt;
	struct ss_pair *p = w->p;
	int rc, ret = 0;
	unsigned int r;
	unsigned long faults_before;
	__vaddr_t va2;
	__u64 t0;

	p->seq = 0;
	p->state = SS_RW;
	p->faults = 0;
	p->ok_reads = 0;
	p->violations = 0;
	p->quit = 0;
	w->ready = 0;
	w->halt_ms = halt_ms;
	/* Pre-fault: a never-touched anon mapping would make the reader's
	 * first probe a demand fault (suppressed under uknofault, with the
	 * blocking populate path re-queueing the thread) - the witness must
	 * start from a present page so probe outcomes reflect only
	 * shootdown correctness.
	 */
	memset((void *)w->va, 0x5A, SS_PAGE);

	rt = uk_sched_thread_create(ss_sched_cpu(w->reader_cpu), ss_mpr_reader,
				    w, "b0-mpr-r");
	if (unlikely(!rt))
		return -ENOMEM;
	t0 = ukplat_monotonic_clock();
	while (!uk_load_n(&w->ready) &&
	       ukplat_monotonic_clock() - t0 < SS_MS(2000))
		ss_poll_pause(SS_MS(1));
	if (!uk_load_n(&w->ready)) {
		uk_store_n(&p->quit, 1);
		return -EAGAIN;
	}
	/* Don't start the rounds until the reader demonstrably reads the
	 * present page: proves it runs and is warm on its CPU.
	 */
	t0 = ukplat_monotonic_clock();
	while (!uk_load_n(&p->ok_reads) &&
	       ukplat_monotonic_clock() - t0 < SS_MS(5000))
		ss_poll_pause(SS_MS(1));
	if (!uk_load_n(&p->ok_reads)) {
		uk_store_n(&p->quit, 1);
		return -ETIMEDOUT;
	}

	for (r = 1; r <= rounds && !ret; r++) {
		ss_poll_pause(SS_MS(1));
		faults_before = uk_load_n(&p->faults);
		uk_store_n(&p->state, SS_FLIP);
		uk_store_n(&p->seq, 4 * r + 1);
		rc = uk_vma_unmap(w->vas, w->va, SS_PAGE, 0);
		if (rc) {
			ret = rc;
			break;
		}
		uk_store_n(&p->state, SS_NONE); /* unmapped window */
		/* Correct shootdown: the pinned reader must fault on its
		 * next fenced probe. It only samples once it reaches a
		 * fence point (and on a single-thread schedcoop runqueue a
		 * yield can wait for the tick), so keep the window open
		 * until it demonstrably faults, bounded by a deadline. A
		 * real coherence break never faults, so it trips the
		 * deadline; a merely slow witness stays within it.
		 */
		{
			__u64 dl = ukplat_monotonic_clock() + SS_MS(2000);

			while (uk_load_n(&p->faults) <= faults_before &&
			       ukplat_monotonic_clock() < dl)
				ss_poll_pause(SS_MS(1));
			if (uk_load_n(&p->faults) <= faults_before) {
				uk_pr_err("ukvmem_smpstress: cpu%u kept a live "
					  "mapping through unmap (round %u)\n",
					  w->reader_cpu, r);
				ret = -EIO;
			}
		}
		uk_store_n(&p->state, SS_FLIP);
		uk_store_n(&p->seq, 4 * r + 3);
		va2 = w->va;
		rc = uk_vma_map(w->vas, &va2, SS_PAGE,
				UK_PAGING_PAGE_ATTR_PROT_RW,
				UK_VMA_MAP_REPLACE | UK_VMA_MAP_POPULATE,
				"b0mpr", &uk_vma_anon_ops, NULL);
		if (rc) {
			ret = rc;
			break;
		}
		if (va2 != w->va) {
			ret = -EADDRINUSE;
			break;
		}
		memset((void *)va2, 0x5A, SS_PAGE);
		uk_store_n(&p->state, SS_RW); /* window closed */
	}
	uk_store_n(&p->quit, 1);

	if (!ret && uk_load_n(&p->violations)) {
		uk_pr_err("ukvmem_smpstress: %lu stale samples on cpu%u\n",
			  uk_load_n(&p->violations), w->reader_cpu);
		ret = -EIO;
	}
	if (!ret && !uk_load_n(&p->faults))
		ret = -ENODATA;
	uk_pr_err(
	    "ukvmem_smpstress: mpr cpu%u r=%u faults=%lu ok=%lu viol=%lu\n",
	    w->reader_cpu, rounds, uk_load_n(&p->faults),
	    uk_load_n(&p->ok_reads), uk_load_n(&p->violations));
	return ret;
}

/* --- remap-visibility witness (test_2) --------------------------------------
 */
struct ss_rm {
	volatile unsigned char *v;
	struct ss_pair *p;
};

static void __noreturn ss_rm_reader(void *arg)
{
	struct ss_rm *r = arg;
	struct ss_pair *p = r->p;
	unsigned long b;
	unsigned char c, s;

	while (!uk_load_n(&p->quit)) {
		b = uk_load_n(&p->seq);
		if (b && !(b & 1)) { /* stable epoch */
			/* fence: apply pending invalidations first */
			uk_sched_yield();
			c = r->v[0]; /* word0 filled last */
			s = uk_load_n(&p->seq);
			if (s == b) {
				if (c != ss_expect_pat(b))
					uk_inc(&p->violations); /* stale */
				uk_inc(&p->ok_reads);
			}
		}
	}
	uk_thread_exit();
}

static void __noreturn ss_place_thread(void *arg)
{
	struct ss_pair *p = arg;

	uk_store_n(&p->seq, 1);
	uk_thread_exit();
}

/* Every started CPU MUST run a thread queued on its scheduler. The
 * other cases pin witnesses to specific CPUs, so this case is their
 * precondition: a scheduler that never drains its queue silently
 * starves exactly the half of the soak that proves shootdown (it did:
 * a 30 s soak observed zero churn rounds on even CPUs while odd-CPU
 * observers happily sampled).
 */
UK_TESTCASE(ukvmem_smpstress, test_0_thread_cpu_placement)
{
	unsigned int cpu, failed = 0;
	struct uk_thread *t;

	ss_scan_cpus();
	if (ss_ncpu < 2) {
		uk_pr_err("ukvmem_smpstress: single scheduler, skipping\n");
		return;
	}
	uk_pr_err("ukvmem_smpstress: main sched=%p cpu_id=%d\n",
		  (void *)uk_sched_current(), uk_sched_current()->cpu_id);
	{
		struct uk_sched *x;

		for (x = uk_sched_head; x; x = x->next)
			uk_pr_err(
			    "ukvmem_smpstress: sched %p cpu_id=%d started=%d\n",
			    (void *)x, x->cpu_id, x->is_started);
	}
	for (cpu = 0; cpu < ss_ncpu && cpu < 8; cpu++) {
		struct ss_pair *p = &ss_pairs[cpu];

		p->seq = 0;
		t = uk_sched_thread_create(ss_sched_cpu(cpu), ss_place_thread,
					   p, "b0-place");
		if (!t) {
			uk_pr_err("ukvmem_smpstress: place create cpu%u NULL\n",
				  cpu);
			failed++;
			continue;
		}
		{
			__u64 dl = ukplat_monotonic_clock() + SS_MS(2000);

			while (!uk_load_n(&p->seq) &&
			       ukplat_monotonic_clock() < dl)
				ss_poll_pause(SS_MS(1));
		}
		if (!uk_load_n(&p->seq)) {
			uk_pr_err("ukvmem_smpstress: cpu%u never ran thread\n",
				  cpu);
			failed++;
		}
	}
	UK_TEST_EXPECT_SNUM_EQ(failed, 0);
	return;
}

UK_TESTCASE(ukvmem_smpstress, test_1_unmap_must_cross_fault)
{
	static struct ss_mpr w;
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t va = 0;
	int rc;

	if (ss_ncpu < 2)
		return;
	w.vas = vas;
	w.reader_cpu = 1;
	w.p = &ss_pairs[0];
	va = ss_find_slot(vas, SS_PAGE);
	rc = uk_vma_map(vas, &va, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW, 0,
			"b0t1", &uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	w.va = va;
	UK_TEST_EXPECT_SNUM_EQ(ss_mpr_run(&w, SS_ROUNDS, 0), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, SS_PAGE, 0), 0);
	return;
}

UK_TESTCASE(ukvmem_smpstress, test_2_remap_visibility)
{
	static struct ss_rm rm;
	struct uk_vas *vas = uk_vas_get_active();
	struct ss_pair *p = &ss_pairs[1];
	struct uk_thread *rt;
	__vaddr_t va = 0, va2;
	unsigned long r;
	int rc, ret = 0;
	__u64 t0;

	if (ss_ncpu < 2)
		return;
	va = ss_find_slot(vas, SS_PAGE);
	rc = uk_vma_map(vas, &va, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW, 0,
			"b0t2", &uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	ss_fill(va, 1); /* round 1 visible under seq=2 */
	p->seq = 2;
	p->violations = 0;
	p->ok_reads = 0;
	p->quit = 0;
	rm.v = (volatile unsigned char *)va;
	rm.p = p;
	rt = uk_sched_thread_create(ss_sched_cpu(1), ss_rm_reader, &rm,
				    "b0t2-r");
	UK_TEST_EXPECT_NOT_NULL(rt);
	t0 = ukplat_monotonic_clock();
	while (!uk_load_n(&p->ok_reads) &&
	       ukplat_monotonic_clock() - t0 < SS_MS(2000))
		ss_poll_pause(SS_MS(1));

	for (r = 1; r <= SS_ROUNDS && !ret; r++) {
		uk_store_n(&p->seq, 2 * r - 1); /* ODD: update in flight */
		va2 = va;
		rc = uk_vma_map(vas, &va2, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW,
				UK_VMA_MAP_REPLACE | UK_VMA_MAP_POPULATE,
				"b0t2", &uk_vma_anon_ops, NULL);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		UK_TEST_EXPECT_SNUM_EQ(va2, va);
		ss_fill(va, r);
		uk_store_n(&p->seq, 2 * r); /* EVEN: round r visible */
		ss_poll_pause(SS_MS(1));
	}
	uk_store_n(&p->quit, 1);
	uk_pr_err("ukvmem_smpstress: remap r=%lu ok=%lu viol=%lu\n", r,
		  uk_load_n(&p->ok_reads), uk_load_n(&p->violations));
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&p->violations), 0);
	UK_TEST_EXPECT(uk_load_n(&p->ok_reads) > 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, SS_PAGE, 0), 0);
	UK_TEST_EXPECT_SNUM_EQ(ret, 0);
	return;
}

UK_TESTCASE(ukvmem_smpstress, test_3_frame_reuse_poison)
{
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t owner_va = 0, fresh_va = 0;
	const volatile unsigned char *z;
	unsigned int r, i, nz;
	int rc;

	if (ss_ncpu < 2)
		return;
	owner_va = ss_find_slot(vas, 8 * SS_PAGE);
	rc =
	    uk_vma_map(vas, &owner_va, 8 * SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW,
		       0, "b0t3o", &uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);

	for (r = 0; r < SS_ROUNDS; r++) {
		memset((void *)owner_va, 0xA5 + (r & 0xF), 8 * SS_PAGE);
		UK_TEST_EXPECT_SNUM_EQ(
		    uk_vma_unmap(vas, owner_va, 8 * SS_PAGE, 0), 0);
		/* 3a: mapping gone -> must fault. Surviving RW = bug. */
		UK_TEST_EXPECT(!ss_readable(owner_va, SS_PROBE_LEN));
		/* 3b: fresh anon over the recycled frames: zero-fill is
		 * mandated unless UNINITIALIZED is requested.
		 */
		fresh_va = ss_find_slot(vas, 8 * SS_PAGE);
		rc = uk_vma_map(vas, &fresh_va, 8 * SS_PAGE,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0, "b0t3f",
				&uk_vma_anon_ops, NULL);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		z = (const volatile unsigned char *)fresh_va;
		nz = 0;
		for (i = 0; i < 8 * SS_PAGE; i++)
			nz += z[i] != 0;
		UK_TEST_EXPECT_SNUM_EQ(nz, 0);
		UK_TEST_EXPECT_SNUM_EQ(
		    uk_vma_unmap(vas, fresh_va, 8 * SS_PAGE, 0), 0);
		rc = uk_vma_map(vas, &owner_va, 8 * SS_PAGE,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0, "b0t3o",
				&uk_vma_anon_ops, NULL);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	}
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, owner_va, 8 * SS_PAGE, 0), 0);
	return;
}

UK_TESTCASE(ukvmem_smpstress, test_4_halted_cpu_epoch)
{
	static struct ss_mpr w;
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t va = 0;
	int rc;

	if (ss_ncpu < 2)
		return;
	w.vas = vas;
	w.reader_cpu = 1;
	w.p = &ss_pairs[2];
	va = ss_find_slot(vas, SS_PAGE);
	rc = uk_vma_map(vas, &va, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW, 0,
			"b0t4", &uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	w.va = va;
	UK_TEST_EXPECT_SNUM_EQ(ss_mpr_run(&w, SS_ROUNDS / 4, 1), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, SS_PAGE, 0), 0);
	return;
}

/* --- soak (test_5): all witnesses concurrently, every CPU ------------------
 *
 * Even CPUs run churners (NONE/RW flip + full REPLACE refill per round,
 * regions 0..nchurn-1); odd CPUs run observers that sample EVERY churner
 * region under both protocols (state-window witness for the RW flip,
 * seqlock witness for the refill) with 1 ms halts between scan passes so
 * wake-from-halt re-fencing is exercised on every observing CPU.
 */
struct ss_ctx {
	unsigned int ridx;
	volatile unsigned long pa; /* leaf paddr after publish */
	struct uk_vas *vas;
	__vaddr_t va;
	struct ss_pair *p;
	unsigned long nregions;
	__u64 deadline;
};

static void __maybe_unused __noreturn ss_churner(void *arg)
{
	struct ss_ctx *c = arg;
	struct ss_pair *p = c->p;
	unsigned long r = 1;
	unsigned long ec = uk_load_n(&p->epoch);
	unsigned int i2;

	int rc;

	/* Full invalidation cycle: unmap (PTE clear + shootdown, frame
	 * free) -> unmapped window -> remap fresh frame -> populate ->
	 * poison fill. Observers judge both the unmapped window (must
	 * fault) and the stable even-epoch content (must be the fresh
	 * pattern, never the old one).
	 */
	while (ukplat_monotonic_clock() < c->deadline) {
		uk_store_n(&p->epoch, ++ec);
		uk_store_n(&p->state, SS_FLIP);
		uk_store_n(&p->seq, 2 * r - 1); /* ODD: update in flight */
		rc = uk_vma_unmap(c->vas, c->va, SS_PAGE, 0);
		if (rc) {
			uk_pr_err("ukvmem_smpstress: churn unmap rc=%d\n", rc);
			uk_inc(&p->violations);
			break;
		}
		uk_store_n(&p->epoch, ++ec);
		uk_store_n(&p->state, SS_NONE); /* unmapped window */
		ss_poll_pause(SS_MS(1));
		uk_store_n(&p->epoch, ++ec);
		uk_store_n(&p->state, SS_FLIP);
		{
			__vaddr_t va2 = c->va;

			rc = uk_vma_map(
			    c->vas, &va2, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW,
			    UK_VMA_MAP_REPLACE | UK_VMA_MAP_POPULATE, "b0soak",
			    &uk_vma_anon_ops, NULL);
			if (rc || va2 != c->va) {
				uk_pr_err("ukvmem_smpstress: churn map "
					  "rc=%d va=0x%016lx\n",
					  rc, (unsigned long)va2);
				uk_inc(&p->violations);
				break;
			}
		}
		ss_fill(c->va, r);
		/* Publish AFTER the fill: an epoch-stable window can
		 * then never straddle fill bytes in flight.
		 */
		uk_store_n(&p->epoch, ++ec);
		uk_store_n(&p->state, SS_RW);
		uk_store_n(&p->seq, 2 * r); /* EVEN: round published */
		if (*(volatile unsigned char *)c->va !=
		    (unsigned char)SS_PAT(r)) {
			uk_pr_err(
			    "ukvmem_smpstress: r%u FILL-ERASED round=%lu\n",
			    c->ridx, r);
			uk_inc(&p->violations);
			uk_inc(&p->v_pat);
		}
		c->pa = ss_walk_abs(c->vas->pt, c->va);
		if (c->pa != ~0UL && !(c->pa & 1) &&
		    *(volatile unsigned char *)(uintptr_t)
			    pgarch_directmap_paddr_to_vaddr(c->pa) !=
			(unsigned char)SS_PAT(r)) {
			uk_pr_err("ukvmem_smpstress: r%u FILL-DM-ZERO "
				  "round=%lu pa=0x%lx\n",
				  c->ridx, r, c->pa);
			uk_inc(&p->violations);
			uk_inc(&p->v_spur);
		}
		uk_inc(&p->rounds);
		r++;
		/* Keep sampling our own page through the RW phase: an
		 * external zeroing of this frame (recycle race) hits
		 * this check too, not only the observer.
		 */
		for (i2 = 0; i2 < 2000; i2++) {
			unsigned char vb = *(volatile unsigned char *)c->va;
			int db = ss_dm_byte(c->pa);

			if (vb != (unsigned char)SS_PAT(r - 1) ||
			    (db >= 0 && db != (unsigned char)SS_PAT(r - 1))) {
				unsigned long nw =
				    ss_walk_abs(c->vas->pt, c->va);
				const struct uk_vma *v =
				    uk_vma_find(c->vas, c->va);

				uk_pr_err("ukvmem_smpstress: r%u RW-ZEROED "
					  "round=%lu pub=0x%lx pubdm=%d "
					  "va=0x%02x now=0x%lx nowdm=%d "
					  "vma=%p(%s)\n",
					  c->ridx, r - 1, c->pa, db, vb, nw,
					  ss_dm_byte(nw), (void *)v,
					  v && v->name ? v->name : "?");
				uk_inc(&p->violations);
				uk_inc(&p->v_spur);
				break;
			}
		}
		ss_poll_pause(SS_MS(1));
	}
	uk_store_n(&p->quit, 1);
	uk_thread_exit();
}

static void __maybe_unused __noreturn ss_observer(void *arg)
{
	struct ss_ctx *self = arg;
	struct ss_ctx *regions =
	    (struct ss_ctx *)(void *)self->vas; /* churner ctx array base */
	struct ss_pair *pairs = self->p;
	unsigned long n = self->nregions, j;
	struct ss_pair *p;
	struct ss_ctx *c;
	unsigned long a, b, seq1, seq2, e1, e2, ppk;
	int rc;
	unsigned char got;
	unsigned int pass = 0;

	while (ukplat_monotonic_clock() < self->deadline) {
		if (!(pass++ % 8))
			ss_poll_pause(SS_MS(1));
		for (j = 0; j < n; j++) {
			c = &regions[j];
			p = &pairs[j];
			if (uk_load_n(&p->quit))
				continue;
			b = uk_load_n(&p->state);
			/* The epoch pins the phase the probe must see:
			 * every churner state transition bumps it, so a
			 * window whose yield lets the churner run a full
			 * round (NONE->RW->NONE, same seq parity) is
			 * discarded instead of judged. Stores are
			 * ordered epoch-before-state; on x86 TSO an
			 * observer that loads the new state also loads
			 * its epoch.
			 */
			e1 = uk_load_n(&p->epoch);
			ppk = ss_walk_abs(c->vas->pt, c->va);
			{
				unsigned long pub = uk_load_n(&c->pa);

				if (ppk != ~0UL && pub && ppk != pub)
					uk_inc(&p->d_pte);
			}
			/* fence before probing (see header) */
			uk_sched_yield();
			rc = ss_readable(c->va, SS_PROBE_LEN);
			seq1 = uk_load_n(&p->seq);
			got = 0;
			if (rc && !ss_read_byte(c->va, &got)) {
				/* Mapping vanished between probe and
				 * content read: unjudgeable straddle,
				 * not a violation.
				 */
				uk_inc(&p->d_state);
				continue;
			}
			a = uk_load_n(&p->state);
			e2 = uk_load_n(&p->epoch);
			seq2 = uk_load_n(&p->seq);
			uk_inc(&p->samples);
			if (a == SS_FLIP) {
				uk_inc(&p->d_flip);
				continue;
			}
			if (a != b) {
				uk_inc(&p->d_state);
				continue;
			}
			if (e1 != e2) {
				uk_inc(&p->d_epoch);
				continue;
			}
			if (seq1 != seq2) {
				uk_inc(&p->d_seq);
				continue;
			}
			if (a == SS_NONE) {
				if (rc) {
					uk_inc(&p->violations);
					uk_inc(&p->v_none);
				} else {
					uk_inc(&p->faults);
				}
			} else if (!rc) { /* spurious fault */
				uk_inc(&p->violations);
				uk_inc(&p->v_spur);
				if (uk_load_n(&p->v_spur) < 6)
					uk_pr_err(
					    "ukvmem_smpstress: r%lu spur "
					    "state=%lu seq=%lu pa_pub=0x%lx "
					    "pre_abs=0x%lx post_abs=0x%lx\n",
					    j, a, seq2, c->pa, ppk,
					    ss_walk_abs(c->vas->pt, c->va));
			} else if (!(seq2 & 1) && got != ss_expect_pat(seq2)) {
				/* stale content */
				unsigned long k = uk_load_n(&p->v_pat);

				uk_inc(&p->violations);
				uk_inc(&p->v_pat);
				if (k < 6) {
					int live = ss_readable(c->va, SS_PAGE);
					unsigned char agb = 0xEE;
					unsigned long pa3 = ppk;
					unsigned char dmb = 0xEE;
					int pb = ss_dm_byte(c->pa);

					if (live)
						(void)ss_read_byte(c->va, &agb);

					if (pa3 != ~0UL && !(pa3 & 1)) {
						__vaddr_t dmva =
						    pgarch_directmap_paddr_to_vaddr(
							pa3);

						dmb = *(volatile unsigned char
							    *)(uintptr_t)dmva;
					}

					uk_pr_err(
					    "ukvmem_smpstress: r%lu pat viol "
					    "seq=%lu got=0x%02x exp=0x%02x "
					    "pubdm=%d again=0x%02x dm=0x%02x "
					    "pa_pub=0x%lx pre_abs=0x%lx\n",
					    j, seq2, got, ss_expect_pat(seq2),
					    pb, agb, dmb, c->pa, ppk);
				}
			} else {
				uk_inc(&p->ok_reads);
			}
		}
	}
	uk_thread_exit();
}

UK_TESTCASE(ukvmem_smpstress, test_5_soak)
{
#if !defined(CONFIG_LIBUKVMEM_TEST_SOAK_SECS) ||                               \
    CONFIG_LIBUKVMEM_TEST_SOAK_SECS <= 0
	return;
#else
	static struct ss_ctx rctx[4], octx[4];
	struct uk_vas *vas = uk_vas_get_active();
	unsigned int nc = (unsigned int)ss_ncpu;
	unsigned int nchurn, i, j;
	unsigned long viol = 0;
	__u64 deadline;
	int rc;

	if (nc < 4 || nc > 8)
		return; /* soak gate: -smp 8 (>= 4 schedulers) */
	nchurn = nc / 2;
	uk_pr_err("ukvmem_smpstress: soak start nc=%u secs=%d\n", nc,
		  CONFIG_LIBUKVMEM_TEST_SOAK_SECS);
	deadline = ukplat_monotonic_clock() +
		   SS_MS(1000LL * CONFIG_LIBUKVMEM_TEST_SOAK_SECS);
	/* Strict phases: map ALL regions before any churner runs.
	 * Interleaving map-i with churner-i creation lets the running
	 * churners' unmap/remap cycles race the placement of later
	 * regions (observed spurious -EEXIST/-EPERM and writes into
	 * half-initialized rctx entries).
	 */
	for (i = 0; i < nchurn; i++) {
		__vaddr_t va = ss_find_slot(vas, SS_PAGE);
		struct ss_pair *p = &ss_pairs[i];

		rc = uk_vma_map(vas, &va, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW,
				0, "b0soak", &uk_vma_anon_ops, NULL);
		if (rc)
			ss_dump_vas(vas, "soak region map");
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		if (rc)
			return;
		ss_fill(va, 1); /* round 1 visible under seq=2 */
		p->seq = 2;
		p->state = SS_RW;
		p->faults = 0;
		p->ok_reads = 0;
		p->violations = 0;
		p->rounds = 0;
		p->epoch = 0;
		p->v_none = 0;
		p->v_spur = 0;
		p->v_pat = 0;
		p->d_flip = 0;
		p->d_epoch = 0;
		p->d_pte = 0;
		p->d_state = 0;
		p->d_seq = 0;
		p->samples = 0;
		p->quit = 0;
		rctx[i].ridx = i;
		rctx[i].vas = vas;
		rctx[i].va = va;
		rctx[i].p = p;
		rctx[i].nregions = 0;
		rctx[i].deadline = deadline;
	}
	for (i = 0; i < nchurn; i++)
		UK_TEST_EXPECT_NOT_NULL(uk_sched_thread_create(
		    ss_sched_cpu(2 * i), ss_churner, &rctx[i], "b0-churn"));
	for (i = 0, j = 0; i < nchurn; i++, j++) {   /* odd CPUs observe */
		octx[j].vas = (struct uk_vas *)rctx; /* churn ctx array base */
		octx[j].p = ss_pairs;		     /* pair array */
		octx[j].nregions = nchurn;
		octx[j].va = 0;
		octx[j].deadline = deadline;
		UK_TEST_EXPECT_NOT_NULL(uk_sched_thread_create(
		    ss_sched_cpu(2 * i + 1), ss_observer, &octx[j], "b0-obs"));
	}
	while (ukplat_monotonic_clock() < deadline + SS_MS(500))
		ss_poll_pause(SS_MS(100));
	for (i = 0; i < nchurn; i++) {
		uk_pr_err("ukvmem_smpstress: soak region%u faults=%lu ok=%lu "
			  "viol=%lu rounds=%lu samp=%lu\n",
			  i, uk_load_n(&ss_pairs[i].faults),
			  uk_load_n(&ss_pairs[i].ok_reads),
			  uk_load_n(&ss_pairs[i].violations),
			  uk_load_n(&ss_pairs[i].rounds),
			  uk_load_n(&ss_pairs[i].samples));
		uk_pr_err("ukvmem_smpstress: soak region%u discard "
			  "flip=%lu state=%lu seq=%lu epoch=%lu\n",
			  i, uk_load_n(&ss_pairs[i].d_flip),
			  uk_load_n(&ss_pairs[i].d_state),
			  uk_load_n(&ss_pairs[i].d_seq),
			  uk_load_n(&ss_pairs[i].d_epoch));
		uk_pr_err("ukvmem_smpstress: soak region%u viol "
			  "none=%lu spur=%lu pat=%lu\n",
			  i, uk_load_n(&ss_pairs[i].v_none),
			  uk_load_n(&ss_pairs[i].v_spur),
			  uk_load_n(&ss_pairs[i].v_pat));
		viol += uk_load_n(&ss_pairs[i].violations);
	}
	/* Activity self-check: the gate must prove it exercised both
	 * witness paths on every region, not just observe idleness.
	 */
	for (i = 0; i < nchurn; i++) {
		UK_TEST_EXPECT(uk_load_n(&ss_pairs[i].rounds) > 0);
		UK_TEST_EXPECT(uk_load_n(&ss_pairs[i].faults) > 0);
		UK_TEST_EXPECT(uk_load_n(&ss_pairs[i].ok_reads) > 0);
	}
	UK_TEST_EXPECT_SNUM_EQ(viol, 0);
	return;
#endif
}

uk_testsuite_register(ukvmem_smpstress, NULL);