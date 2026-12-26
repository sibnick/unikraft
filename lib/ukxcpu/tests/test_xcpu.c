/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * uktest suite for lib/ukxcpu. [Ticket 684061b6f5]
 *
 * Cases: argument contract and stats; per-pair FIFO to a remote
 * consumer; all-to-all messaging across every online CPU; per-CPU
 * stats decomposition (totals equal the sum of the per-CPU rows and
 * attribute the right traffic); ring-full overflow accounting with
 * FIFO preserved; IPI coalescing against a halted target; p99
 * handoff latency against a deliberately busy (crunch + yield
 * cadence) target; and an optional time-bounded all-to-all soak
 * (CONFIG_LIBUKXCPU_SOAK_SECS).
 *
 * Ordering is verified per (src, dst) pair with strictly increasing
 * sequence numbers checked by the destination CPU in the callback -
 * the transport's only ordering promise, and the property its
 * consumers rely on. Helpers return statuses; the uktest assert
 * macros only run in case bodies (they bind the per-case table).
 * Prints use decimal conversions and uk_pr_err because the fork's
 * ukprint mangles non-decimal format directives.
 */

#include <errno.h>
#include <string.h>

#include <uk/config.h>
#include <uk/alloc.h>
#include <uk/essentials.h>
#include <uk/lcpu.h>
#include <uk/intctlr.h>
#include <uk/pal/except.h>
#include <uk/pcpuvar.h>
#include <uk/arch.h>
#include <uk/atomic.h>
#include <uk/cpumask.h>
#include <uk/plat/config.h>
#include <uk/plat/time.h>
#include <uk/print.h>
#include <uk/sched.h>
#include <uk/test.h>
#include <uk/thread.h>
#include <uk/xcpu.h>

#define XC_NCPUS CONFIG_UKPLAT_CPU_MAXCOUNT
#define XC_MSGBUF 8192
#define XC_STACK (16 * 4096)
#define A2A_MSGS 128
#define XTEST_TMO 30000000000LL /* 30 s per barrier */

struct xmsg {
	struct uk_xcpu_msg x;
	unsigned int src, dst, seq;
	__nsec t0;
};

/* Receiver-side state is indexed [dst][src] and written only in
 * callback context on CPU `dst`; the test main reads it only after a
 * drain barrier (see xdrain_all), which orders these writes through
 * the SEQ_CST counter bumps.
 */
static volatile unsigned int rx_next[XC_NCPUS][XC_NCPUS];
static volatile __u64 rx_total[XC_NCPUS];
static volatile __u64 rx_bad_dst, rx_bad_src, rx_bad_seq;
static volatile __u64 rx_bad_shown;

/* Message storage is producer-owned static memory: callbacks never
 * free the messages, and producers only recycle a slot once the
 * delivery barrier proved the previous round was consumed.
 */
static struct xmsg msgpool[XC_MSGBUF];

static struct uk_cpumask xc_onmask;
static unsigned int xc_ncpu;
static unsigned int xc_self;
static unsigned int xc_bootcpu = ~0u;

static void xcb(struct uk_xcpu_msg *xm)
{
	struct xmsg *m = __containerof(xm, struct xmsg, x);
	unsigned int me = uk_xcpu_self();

	if (unlikely(m->dst != me))
		uk_fetch_add_relax(&rx_bad_dst, 1);
	else if (unlikely(m->src >= XC_NCPUS))
		uk_fetch_add_relax(&rx_bad_src, 1);
	else if (unlikely(m->seq != rx_next[me][m->src])) {
		uk_fetch_add_relax(&rx_bad_seq, 1);
		if (uk_fetch_add_relax(&rx_bad_shown, 1) < 8)
			uk_pr_err(
			    "ukxcpu xcb: cpu%u pair%u got=%u exp=%u\n", me,
			    m->src, m->seq,
			    (unsigned int)uk_load_n(&rx_next[me][m->src]));
	} else
		uk_store_n(&rx_next[me][m->src], m->seq + 1);
	uk_fetch_add(&rx_total[me], 1);
}

static void xreset(void)
{
	unsigned int i, j;

	for (i = 0; i < XC_NCPUS; i++) {
		uk_store_n(&rx_total[i], 0);
		for (j = 0; j < XC_NCPUS; j++)
			uk_store_n(&rx_next[i][j], 0);
	}
	uk_store_n(&rx_bad_dst, 0);
	uk_store_n(&rx_bad_src, 0);
	uk_store_n(&rx_bad_seq, 0);
	uk_store_n(&rx_bad_shown, 0);
}

static int xdrain_all(void);

static void xc_setup(void)
{
	unsigned int c;

	/* The suite runs on the boot main thread; schedcoop work
	 * stealing would happily move it (and with it uk_xcpu_self()),
	 * so pin it to its boot CPU: the producer slot of everything
	 * this thread sends is then stable forever.
	 */
	if (xc_bootcpu == ~0u) {
		struct uk_cpumask m;

		xc_bootcpu = uk_xcpu_self();
		uk_cpumask_zero(&m);
		uk_cpumask_set_cpu(xc_bootcpu, &m);
		UK_ASSERT(
		    uk_sched_thread_setaffinity(uk_thread_current(), &m) == 0);
	}
	xc_self = uk_xcpu_self();
	uk_cpumask_online(&xc_onmask);
	xc_ncpu = 0;
	for (c = 0; c < XC_NCPUS; c++)
		if (uk_cpumask_test_cpu(c, &xc_onmask))
			xc_ncpu++;
	/* Settle anything still in flight from a previous case before
	 * resetting the receiver counters: leftover callbacks run
	 * cleanly now instead of failing sequence checks later.
	 */
	if (xc_ncpu > 1 && uk_xcpu_work_pending())
		(void)xdrain_all();
	xreset();
}

static int xc_skip_up(void)
{
	return xc_ncpu < 2;
}

/* Scheduler instance started on CPU `cpu`; the retry loop is cheap
 * insurance that the AP's scheduler is advertised (ukboot brings APs
 * up before the init table runs).
 */
static struct uk_sched *sched_of(unsigned int cpu)
{
	struct uk_sched *s;
	int i;

	for (i = 0; i < 100; i++) {
		s = uk_sched_get_for_cpu((int)cpu);
		if (s)
			return s;
		uk_sched_thread_sleep(1000000LL);
	}
	return NULL;
}

static int xwait_u64(volatile __u64 *ctr, __u64 want, __nsec tmo)
{
	__nsec t0 = ukplat_monotonic_clock();

	while (uk_load_n(ctr) != want) {
		__nsec now = ukplat_monotonic_clock();

		if (now - t0 > tmo) {
			uk_pr_err("ukxcpu test: timeout start=%llu now=%llu "
				  "delta=%llu limit=%llu\n",
				  (unsigned long long)t0,
				  (unsigned long long)now,
				  (unsigned long long)(now - t0),
				  (unsigned long long)tmo);
			return -ETIMEDOUT;
		}
		uk_sched_thread_sleep(1000000LL);
	}
	return 0;
}

/* ---- pinned case threads --------------------------------------- */

/* Producer stability: uk_xcpu_send derives the pair's producer slot
 * from the EXECUTING CPU, and the schedcoop work-stealing pass moves
 * any runnable or expired thread whose affinity allows the stealer.
 * A thread created with the open default affinity could therefore be
 * homed on another CPU before it pins itself and would produce into a
 * different CPU's pair ring (two producers in one SPSC ring). Case
 * threads are built with uk_thread_init_fn1() instead: the affinity
 * mask is applied while the thread is still off-queue - rehome homes
 * it on its CPU and kicks that CPU - and it is added to its
 * scheduler only afterwards, so it can never run anywhere but its
 * pinned CPU. The first instruction it runs bumps the `w_pinned`
 * handshake the test main waits on before releasing work.
 */
struct wctx {
	unsigned int cpu;
	unsigned int poolbase;
	struct uk_thread t;
};

static volatile __u64 w_pinned;

static struct uk_thread *spawn_pinned(struct uk_sched *s,
				      __noreturn void (*fn)(void *), void *argp,
				      const char *name, unsigned int cpu,
				      struct wctx *slot)
{
	struct uk_cpumask m;
	int rc;

	uk_cpumask_zero(&m);
	uk_cpumask_set_cpu(cpu, &m);

	/* a_uktls must be non-NULL: init pairs the ukthread TLS area
	 * with the per-thread ectx; without it a thread cannot exit
	 * (the termination table asserts ECTX).
	 */
	rc = uk_thread_init_fn1(&slot->t, fn, argp, uk_alloc_get_default(),
				XC_STACK, NULL, 0, uk_alloc_get_default(),
				false, NULL, name, NULL, NULL);
	if (rc) {
		uk_pr_err("ukxcpu test: thread init %s cpu%u rc=%d\n", name,
			  cpu, rc);
		return NULL;
	}
	/* Affinity before the queue: uk_sched_thread_add() sets `sched`
	 * itself (asserting it was unset) and setaffinity() needs a
	 * scheduler, so record the mask on the off-queue thread exactly
	 * the way setaffinity() would. The steal scan and the pick
	 * checks consult `affinity` from the first moment the thread is
	 * visible: no window.
	 */
	uk_cpumask_copy(&slot->t.affinity, &m);
	slot->t.affinity_set = 1;
	slot->cpu = cpu;
	rc = uk_sched_thread_add(s, &slot->t);
	if (rc) {
		uk_pr_err("ukxcpu test: thread add %s cpu%u rc=%d\n", name, cpu,
			  rc);
		return NULL;
	}
	return &slot->t;
}

/* ---- drain barrier --------------------------------------------- */

/* Callbacks execute in the destination CPU's context only. Reading
 * the receiver-side counters therefore requires every online CPU to
 * have taken in its inbound traffic first. One persistent drain
 * thread per remote online CPU (pinned like the case threads) wakes
 * on a generation counter, runs one full unbounded drain, and acks;
 * xdrain_all() bumps the generation and waits for one ack per drain
 * thread, giving the test main a join point after which the counters
 * are final. Late acks of a timed-out generation simply get absorbed
 * by the equality of the next wait (cumulative counting).
 */
static struct wctx drain_ctx[XC_NCPUS];
static volatile int drain_park;
static volatile __u64 dgen;
static volatile __u64 dack;
static unsigned int drain_n;
static int drain_ready;

static __noreturn void drain_worker(void *argp __maybe_unused)
{
	__u64 seen = 0;

	for (;;) {
		/* Parked: long sleeps, so the CPU keeps reaching its
		 * idle halt (the coalescing case needs halt windows).
		 */
		while (uk_load_n(&dgen) == seen)
			uk_sched_thread_sleep(
			    uk_load_n(&drain_park) ? 50000000LL : 1000000LL);
		seen = uk_load_n(&dgen);
		uk_xcpu_drain_self();
		uk_fetch_add(&dack, 1);
	}
}

static int xdrain_all(void)
{
	__u64 gen, want;
	unsigned int cpu;
	int rc;

	if (!drain_ready) {
		drain_n = 0;
		for (cpu = 0; cpu < XC_NCPUS; cpu++) {
			struct uk_sched *s;

			if (!uk_cpumask_test_cpu(cpu, &xc_onmask) ||
			    cpu == xc_self)
				continue;
			s = sched_of(cpu);
			if (!s)
				return -ENODEV;
			if (!spawn_pinned(s, drain_worker, &drain_ctx[cpu],
					  "xc_drn", cpu, &drain_ctx[cpu]))
				return -ENOMEM;
			drain_n++;
		}
		drain_ready = 1;
	}
	if (drain_n == 0) {
		uk_xcpu_drain_self();
		return 0;
	}

	uk_fetch_add(&dgen, 1);
	gen = uk_load_n(&dgen);
	want = gen * drain_n;
	rc = xwait_u64(&dack, want, XTEST_TMO);
	if (rc)
		uk_pr_err("ukxcpu test: drain rc=%d gen=%llu ack=%llu "
			  "want=%llu n=%u\n",
			  rc, (unsigned long long)gen,
			  (unsigned long long)uk_load_n(&dack),
			  (unsigned long long)want, drain_n);
	uk_xcpu_drain_self();
	return rc;
}

/* ---- workers ---------------------------------------------------- */

/* A case creates its workers on their CPUs' schedulers and stops
 * them with `w_stop`, waiting on `w_exited`. Between jobs a worker
 * yields through its scheduler: yielding is also the destination-side
 * drain point, so inbound traffic keeps moving; only the cases that
 * want a provably undrained target use spin phases.
 */
static volatile int w_stop;
static volatile __u64 w_exited;
static volatile unsigned int a2a_round;

/* `nexit` is the number of workers sharing `w_stop`/`w_exited` in
 * the calling case (one for the single-target cases, one per online
 * CPU for the all-to-all and soak cases).
 */
static int stop_workers(unsigned int nexit)
{
	int rc;

	uk_store_n(&w_stop, 1);
	/* Kick any a2a worker parked in its inter-round wait. */
	uk_fetch_add(&a2a_round, 1);
	rc = xwait_u64(&w_exited, (__u64)nexit, XTEST_TMO);
	if (rc) {
		uk_pr_err(
		    "ukxcpu test: worker stop rc=%d exited=%llu want=%u\n", rc,
		    (unsigned long long)uk_load_n(&w_exited), nexit);
		return rc;
	}
	/* Take in whatever the workers published last: after this
	 * join the receiver counters are final.
	 */
	return xdrain_all();
}

/* Yielder: plain cadence drain consumer (spsc case). */
static __noreturn void yielder_worker(void *argp)
{
	struct wctx *c __maybe_unused = argp;

	uk_fetch_add(&w_pinned, 1);
	while (!uk_load_n(&w_stop))
		uk_sched_thread_sleep(2000000LL);
	uk_fetch_add_relax(&w_exited, 1);
	uk_thread_exit();
}

/* Ring-full target: confirms arrival, spins until released (no
 * schedule(), no halt: the pair ring must fill up untouched), then a
 * yielding loop.
 */
static volatile int rf_go;
static volatile __u64 rf_ready;

static __noreturn void rfspec_worker(void *argp)
{
	struct wctx *c __maybe_unused = argp;

	uk_fetch_add(&w_pinned, 1);
	uk_store_n(&rf_ready, 1);
	while (!uk_load_n(&rf_go))
		uk_arch_spinwait();
	while (!uk_load_n(&w_stop))
		uk_sched_thread_sleep(2000000LL);
	uk_fetch_add_relax(&w_exited, 1);
	uk_thread_exit();
}

/* Busy target for the p99 case: crunch ~100 us, then yield through
 * the scheduler (the bounded drain point of a cooperative target).
 */
static volatile int bp_stop;
static volatile __u64 bp_exited;
static volatile __u64 bp_cycles;

static __noreturn void busy_worker(void *argp)
{
	struct wctx *c __maybe_unused = argp;

	uk_fetch_add(&w_pinned, 1);
	while (!uk_load_n(&bp_stop)) {
		__nsec tend = ukplat_monotonic_clock() + 100000LL;

		while (ukplat_monotonic_clock() < tend)
			uk_arch_spinwait();
		uk_fetch_add_relax(&bp_cycles, 1);
		/* Each park is a schedule() entry (drain point) and
		 * each wake runs through the idle path as well.
		 */
		uk_sched_thread_sleep(50000LL);
	}
	uk_fetch_add_relax(&bp_exited, 1);
	uk_thread_exit();
}

/* ---- all-to-all producers: one per online CPU ------------------- */

static volatile __u64 a2a_exit;
/* Sender-busy time of the round's send loops (sum across senders).
 * [Ticket 004dc02ae4]
 */
static volatile __u64 a2a_send_ns;

static struct wctx a2a_ctx[XC_NCPUS];
static struct wctx spsc_ctx, rf_ctx, bp_ctx, irq_ctx;

static void a2a_round_send(struct wctx *c, unsigned int round)
{
	unsigned int produced = 0;
	unsigned int dst;
	unsigned int i;

	for (dst = 0; dst < XC_NCPUS; dst++) {
		if (dst == c->cpu || !uk_cpumask_test_cpu(dst, &xc_onmask))
			continue;
		for (i = 0; i < A2A_MSGS; i++) {
			struct xmsg *m = &msgpool[c->poolbase + produced + i];

			m->x.fn = xcb;
			m->x.arg = NULL;
			m->src = c->cpu;
			m->dst = dst;
			/* Per-pair sequence: block `round` of
			 * the pair carries
			 * [ (round-1)*A2A_MSGS,
			 * round*A2A_MSGS ), strictly
			 * increasing per (src, dst): what
			 * `xcb` checks.
			 */
			m->seq = (round - 1) * A2A_MSGS + i;
			m->t0 = 0;
			UK_ASSERT(uk_xcpu_send(dst, &m->x) == 0);
		}
		produced += A2A_MSGS;
	}
}

static __noreturn void a2a_worker(void *argp)
{
	struct wctx *c __maybe_unused = argp;
	unsigned int seen = 0;
	__nsec t0;

	uk_fetch_add(&w_pinned, 1);
	while (!uk_load_n(&w_stop)) {
		while (uk_load_n(&a2a_round) == seen && !uk_load_n(&w_stop))
			uk_sched_thread_sleep(100000LL);
		if (uk_load_n(&w_stop))
			break;
		seen = uk_load_n(&a2a_round);
		t0 = ukplat_monotonic_clock();
		a2a_round_send(c, seen);
		uk_fetch_add_relax(&a2a_send_ns, ukplat_monotonic_clock() - t0);
		uk_fetch_add(&a2a_exit, 1);
	}
	uk_fetch_add(&w_exited, 1);
	uk_thread_exit();
}

static int a2a_spawn(unsigned int *n)
{
	unsigned int cpu;

	*n = 0;
	uk_store_n(&a2a_send_ns, 0);
	for (cpu = 0; cpu < XC_NCPUS; cpu++) {
		struct uk_sched *s;
		struct uk_thread *t;

		if (!uk_cpumask_test_cpu(cpu, &xc_onmask))
			continue;
		s = sched_of(cpu);
		if (!s)
			return -ENODEV;
		a2a_ctx[cpu].poolbase = cpu * (XC_NCPUS - 1) * A2A_MSGS;
		t = spawn_pinned(s, a2a_worker, &a2a_ctx[cpu], "xc_a2a", cpu,
				 &a2a_ctx[cpu]);
		if (!t)
			return -ENOMEM;
		(*n)++;
	}
	return 0;
}

/* Wait until every online CPU received `cum_per_dst` messages; on
 * timeout dump where the stalled CPU's inbound traffic stopped, so
 * a lost or mis-routed message is identifiable without a debugger.
 */
static int a2a_wait_delivery(__u64 cum_per_dst)
{
	unsigned int cpu;

	for (cpu = 0; cpu < XC_NCPUS; cpu++) {
		unsigned int src;

		if (!uk_cpumask_test_cpu(cpu, &xc_onmask))
			continue;
		if (xwait_u64(&rx_total[cpu], cum_per_dst, XTEST_TMO)) {
			uk_pr_err("ukxcpu a2a: deliv stuck cpu%u have=%llu "
				  "want=%llu\n",
				  cpu,
				  (unsigned long long)uk_load_n(&rx_total[cpu]),
				  (unsigned long long)cum_per_dst);
			for (src = 0; src < XC_NCPUS; src++) {
				if (src == cpu)
					continue;
				uk_pr_err("ukxcpu a2a:  pair %u->%u next=%u\n",
					  src, cpu,
					  uk_load_n(&rx_next[cpu][src]));
			}
			return -ETIMEDOUT;
		}
	}
	return 0;
}

#if CONFIG_LIBUKXCPU_SOAK_SECS > 0
/* 0 if nothing flagged a violation and every online (src, dst) pair
 * saw exactly `per_pair` messages in strictly increasing sequence.
 */
static int a2a_order_ok(unsigned int per_pair)
{
	unsigned int dst, src;

	if (uk_load_n(&rx_bad_dst) || uk_load_n(&rx_bad_src) ||
	    uk_load_n(&rx_bad_seq))
		return -1;
	for (dst = 0; dst < XC_NCPUS; dst++) {
		if (!uk_cpumask_test_cpu(dst, &xc_onmask))
			continue;
		for (src = 0; src < XC_NCPUS; src++) {
			if (src == dst || !uk_cpumask_test_cpu(src, &xc_onmask))
				continue;
			if (uk_load_n(&rx_next[dst][src]) != per_pair)
				return -2;
		}
	}
	return 0;
}
#endif /* CONFIG_LIBUKXCPU_SOAK_SECS > 0 */

/* Send `n` tagged messages with sequence numbers [base, base+n) from
 * self to `dst`, consuming msgpool slots [poolbase, poolbase+n).
 * `pace_ns` spaces the sends apart when non-zero.
 */
static void xsend_seq(unsigned int dst, unsigned int poolbase,
		      unsigned int base, unsigned int n, int pace_ns)
{
	unsigned int i;
	__nsec t_next = 0;

	for (i = 0; i < n; i++) {
		struct xmsg *m = &msgpool[poolbase + i];

		if (pace_ns > 0) {
			__nsec now;

			if (!t_next)
				t_next = ukplat_monotonic_clock();
			t_next += pace_ns;
			while ((now = ukplat_monotonic_clock()) < t_next)
				uk_arch_spinwait();
		}
		m->x.fn = xcb;
		m->x.arg = NULL;
		m->src = uk_xcpu_self();
		m->dst = dst;
		m->seq = base + i;
		m->t0 = ukplat_monotonic_clock();
		UK_ASSERT(uk_xcpu_send(dst, &m->x) == 0);
	}
}

/* Common spawn preamble for the single-target cases: reset the
 * handshake counters, then wait for the worker to confirm it runs on
 * `dst` before the case floods it.
 */
static int spawn_wait_one(struct uk_sched *s, __noreturn void (*fn)(void *),
			  const char *name, unsigned int dst, struct wctx *slot)
{
	uk_store_n(&w_stop, 0);
	uk_store_n(&w_exited, 0);
	uk_store_n(&w_pinned, 0);
	if (!spawn_pinned(s, fn, slot, name, dst, slot))
		return -ENOMEM;
	return xwait_u64(&w_pinned, 1, XTEST_TMO);
}

/* Simultaneous clock readers must not observe time moving backwards.
 * This catches the SMP KVM clock race that turned short waits into
 * false 30-second timeouts. [Ticket 684061b6f5]
 */
#define CLOCK_READS 200000
static struct wctx clock_ctx[XC_NCPUS];
static volatile int clock_go;
static volatile __u64 clock_done, clock_backwards;

static __noreturn void clock_worker(void *argp __maybe_unused)
{
	__nsec prev, now;
	unsigned int i;

	uk_fetch_add(&w_pinned, 1);
	while (!uk_load_n(&clock_go))
		uk_arch_spinwait();
	prev = ukplat_monotonic_clock();
	for (i = 0; i < CLOCK_READS; i++) {
		now = ukplat_monotonic_clock();
		if (unlikely(now < prev))
			uk_fetch_add_relax(&clock_backwards, 1);
		prev = now;
	}
	uk_fetch_add(&clock_done, 1);
	uk_thread_exit();
}

/* Force seven stale hints and publish a real message between the
 * eighth empty scan and its hint exchange. This deterministically
 * exercises the bounded-drain exit, not a probabilistic timing race.
 */
static struct wctx hint_ctx;
static struct xmsg hint_msg;
static volatile int hint_phase, hint_rc;
static volatile __u64 hint_done;

int uk_xcpu_test_empty_hook(unsigned int cpu, unsigned int pass)
{
	__nsec start;

	if (cpu != xc_self || uk_load_n(&hint_phase) != 1)
		return 0;
	if (pass < 7)
		return 1;
	uk_store_n(&hint_phase, 2);
	start = ukplat_monotonic_clock();
	while (uk_load_n(&hint_phase) != 3 &&
	       ukplat_monotonic_clock() - start < XTEST_TMO)
		uk_arch_spinwait();
	return 0;
}

static __noreturn void hint_worker(void *argp __maybe_unused)
{
	__nsec start;

	uk_fetch_add(&w_pinned, 1);
	start = ukplat_monotonic_clock();
	while (uk_load_n(&hint_phase) != 2 &&
	       ukplat_monotonic_clock() - start < XTEST_TMO)
		uk_arch_spinwait();
	if (uk_load_n(&hint_phase) == 2) {
		hint_msg.x.fn = xcb;
		hint_msg.src = uk_xcpu_self();
		hint_msg.dst = xc_self;
		hint_msg.seq = 0;
		uk_store_n(&hint_rc, uk_xcpu_send(xc_self, &hint_msg.x));
		uk_store_n(&hint_phase, 3);
	}
	uk_fetch_add(&hint_done, 1);
	uk_thread_exit();
}

/* Test that a maskable interrupt raised inside ring publication is
 * deferred until that producer has finished. The interrupt handler
 * sends into the same pair; both messages must arrive in order.
 */
#if CONFIG_PLAT_KVM && CONFIG_ARCH_X86_64
#define XTEST_IRQ 18
static volatile int irq_test_armed, irq_test_masked, irq_test_ipirc;
static volatile int irq_test_sendrc;
static volatile unsigned int irq_test_handler_cpu;
static volatile __u64 irq_test_done;
static unsigned int irq_test_dst;
static struct wctx irq_reentry_ctx;
static struct xmsg irq_test_msg;
static volatile __u64 ipi_target_hits[XC_NCPUS];

static int ipi_target_handler(void *arg __maybe_unused)
{
	unsigned int cpu = uk_xcpu_self();

	if (cpu < XC_NCPUS)
		uk_fetch_add(&ipi_target_hits[cpu], 1);
	return 1;
}

void uk_xcpu_test_producer_hook(void)
{
	if (uk_xcpu_self() != xc_self || uk_load_n(&irq_test_armed) != 1)
		return;
	uk_store_n(&irq_test_armed, 2);
	uk_store_n(&irq_test_masked, uk_lcpu_irqs_disabled());
	uk_store_n(&irq_test_ipirc,
		   uk_pal_except_send_ipi(
		       uk_pcpuvar_current_get(uk_pcpuvar_cpu_id), XTEST_IRQ));
}

static int irq_reentry_handler(void *arg __maybe_unused)
{
	uk_store_n(&irq_test_handler_cpu, uk_xcpu_self());
	uk_store_n(&irq_test_sendrc,
		   uk_xcpu_send(irq_test_dst, &irq_test_msg.x));
	uk_fetch_add(&irq_test_done, 1);
	return 1;
}
#else
void uk_xcpu_test_producer_hook(void) {}
#endif

/* ------------------------------ cases ---------------------------- */

UK_TESTCASE(ukxcpu, test_clock_monotonic_smp)
{
	unsigned int cpu, count = 0;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	uk_store_n(&clock_go, 0);
	uk_store_n(&clock_done, 0);
	uk_store_n(&clock_backwards, 0);
	uk_store_n(&w_pinned, 0);
	for (cpu = 0; cpu < XC_NCPUS; cpu++) {
		struct uk_sched *s;

		if (!uk_cpumask_test_cpu(cpu, &xc_onmask) || cpu == xc_self)
			continue;
		s = sched_of(cpu);
		UK_TEST_EXPECT_NOT_NULL(s);
		if (!s)
			return;
		UK_TEST_EXPECT_NOT_NULL(
		    spawn_pinned(s, clock_worker, &clock_ctx[cpu], "xc_clock",
				 cpu, &clock_ctx[cpu]));
		count++;
	}
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_pinned, count, XTEST_TMO), 0);
	uk_store_n(&clock_go, 1);
	/* Main reads concurrently too, exercising the boot CPU. */
	{
		__nsec prev = ukplat_monotonic_clock(), now;
		unsigned int i;

		for (i = 0; i < CLOCK_READS; i++) {
			now = ukplat_monotonic_clock();
			if (unlikely(now < prev))
				uk_fetch_add_relax(&clock_backwards, 1);
			prev = now;
		}
	}
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&clock_done, count, XTEST_TMO), 0);
	uk_pr_err("ukxcpu test: clock backwards=%llu readers=%u reads=%u\n",
		  (unsigned long long)uk_load_n(&clock_backwards), count + 1,
		  CLOCK_READS);
	UK_TEST_EXPECT(uk_load_n(&clock_backwards) == 0);
}

UK_TESTCASE(ukxcpu, test_args_and_init)
{
	struct uk_xcpu_stats st;
	struct xmsg m;

	xc_setup();
	UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_init(), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_init(), 0);
	UK_TEST_EXPECT_SNUM_LT((long)uk_xcpu_self(), (long)XC_NCPUS);

	memset(&m, 0, sizeof(m));
	UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_send(xc_self, &m.x), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_send(XC_NCPUS + 3, &m.x), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_send(0, NULL), -EINVAL);

	uk_xcpu_get_stats(&st);
	UK_TEST_EXPECT(uk_xcpu_work_pending() == 0 ||
		       uk_xcpu_work_pending() == 1);
	UK_TEST_EXPECT(uk_xcpu_target_halting(xc_self) == 0);
	UK_TEST_EXPECT(uk_xcpu_target_halting(XC_NCPUS + 1) == 0);
}

/* A real message published at the last empty scan retains a hint. */
UK_TESTCASE(ukxcpu, test_pending_hint_at_drain_limit)
{
	struct uk_sched *s;
	unsigned int src;
	unsigned long flags;
	int pending, phase, rc;
	__u64 before;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	src = (xc_self + 1) % XC_NCPUS;
	s = sched_of(src);
	UK_TEST_EXPECT_NOT_NULL(s);
	if (!s)
		return;
	uk_store_n(&hint_phase, 0);
	uk_store_n(&hint_rc, -1);
	uk_store_n(&hint_done, 0);
	uk_store_n(&w_pinned, 0);
	UK_TEST_EXPECT_NOT_NULL(
	    spawn_pinned(s, hint_worker, &hint_ctx, "xc_hint", src, &hint_ctx));
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_pinned, 1, XTEST_TMO), 0);
	/* Prevent an interrupt from consuming the test hook before the
	 * explicit drain whose bounded exit we are testing.
	 */
	flags = uk_lcpu_save_irqf();
	uk_store_n(&hint_phase, 1);
	uk_xcpu_drain_self();
	phase = uk_load_n(&hint_phase);
	rc = uk_load_n(&hint_rc);
	pending = uk_xcpu_work_pending();
	before = uk_load_n(&rx_total[xc_self]);
	/* Drain even on failure, so this test does not strand a message. */
	uk_xcpu_drain_self();
	uk_lcpu_restore_irqf(flags);
	UK_TEST_EXPECT_SNUM_EQ(phase, 3);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT(pending != 0);
	UK_TEST_EXPECT(before == 0);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&hint_done, 1, XTEST_TMO), 0);
	UK_TEST_EXPECT(uk_load_n(&rx_total[xc_self]) == 1);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
}

/* Check publication with IRQs initially enabled and disabled. The
 * ring's IRQ-off assertion also covers both publication paths.
 */
#if CONFIG_PLAT_KVM && CONFIG_ARCH_X86_64
UK_TESTCASE(ukxcpu, test_ipi_exact_destination)
{
	unsigned int cpu;
	int rc;

	xc_setup();
	if (xc_skip_up() || CONFIG_LIBUKXCPU_IPC_IRQ == XTEST_IRQ) {
		UK_TEST_EXPECT(1);
		return;
	}
	for (cpu = 0; cpu < XC_NCPUS; cpu++)
		uk_store_n(&ipi_target_hits[cpu], 0);
	rc = uk_intctlr_irq_register(XTEST_IRQ, ipi_target_handler, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (rc)
		return;
	for (cpu = 0; cpu < XC_NCPUS; cpu++) {
		if (!uk_cpumask_test_cpu(cpu, &xc_onmask))
			continue;
		rc = uk_pal_except_send_ipi(
		    uk_pcpuvar_lval(cpu, uk_pcpuvar_cpu_id), XTEST_IRQ);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		UK_TEST_EXPECT_SNUM_EQ(
		    xwait_u64(&ipi_target_hits[cpu], 1, XTEST_TMO), 0);
	}
	for (cpu = 0; cpu < XC_NCPUS; cpu++)
		UK_TEST_EXPECT(uk_load_n(&ipi_target_hits[cpu]) ==
			       (uk_cpumask_test_cpu(cpu, &xc_onmask) ? 1 : 0));
	UK_TEST_EXPECT_SNUM_EQ(
	    uk_intctlr_irq_unregister(XTEST_IRQ, ipi_target_handler), 0);
}

UK_TESTCASE(ukxcpu, test_irq_reentrant_producer)
{
	struct uk_sched *s;
	int rc;

	xc_setup();
	if (xc_skip_up() || CONFIG_LIBUKXCPU_IPC_IRQ == XTEST_IRQ) {
		UK_TEST_EXPECT(1);
		return;
	}
	irq_test_dst = (xc_self + 1) % XC_NCPUS;
	s = sched_of(irq_test_dst);
	UK_TEST_EXPECT_NOT_NULL(s);
	if (!s)
		return;
	UK_TEST_EXPECT_SNUM_EQ(spawn_wait_one(s, yielder_worker, "xc_irq2",
					      irq_test_dst, &irq_reentry_ctx),
			       0);
	uk_store_n(&irq_test_armed, 0);
	uk_store_n(&irq_test_masked, 0);
	uk_store_n(&irq_test_ipirc, -1);
	uk_store_n(&irq_test_sendrc, -1);
	uk_store_n(&irq_test_handler_cpu, ~0u);
	uk_store_n(&irq_test_done, 0);
	irq_test_msg.x.fn = xcb;
	irq_test_msg.src = xc_self;
	irq_test_msg.dst = irq_test_dst;
	irq_test_msg.seq = 1;
	msgpool[0].x.fn = xcb;
	msgpool[0].src = xc_self;
	msgpool[0].dst = irq_test_dst;
	msgpool[0].seq = 0;
	rc = uk_intctlr_irq_register(XTEST_IRQ, irq_reentry_handler, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (rc)
		return;
	uk_store_n(&irq_test_armed, 1);
	rc = uk_xcpu_send(irq_test_dst, &msgpool[0].x);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&irq_test_done, 1, XTEST_TMO), 0);
	uk_pr_err("ukxcpu test: irq source=%u handler=%u dst=%u masked=%d "
		  "ipirc=%d sendrc=%d\n",
		  xc_self, uk_load_n(&irq_test_handler_cpu), irq_test_dst,
		  uk_load_n(&irq_test_masked), uk_load_n(&irq_test_ipirc),
		  uk_load_n(&irq_test_sendrc));
	UK_TEST_EXPECT(uk_load_n(&irq_test_masked) != 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&irq_test_ipirc), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&irq_test_sendrc), 0);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&rx_total[irq_test_dst], 2, XTEST_TMO),
			       0);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
	UK_TEST_EXPECT_SNUM_EQ(
	    uk_intctlr_irq_unregister(XTEST_IRQ, irq_reentry_handler), 0);
	UK_TEST_EXPECT_SNUM_EQ(stop_workers(1), 0);
}
#endif

UK_TESTCASE(ukxcpu, test_send_irq_state)
{
	struct uk_sched *s;
	unsigned int dst;
	unsigned long flags;
	int rc, irq_enabled_after;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	dst = (xc_self + 1) % XC_NCPUS;
	s = sched_of(dst);
	UK_TEST_EXPECT_NOT_NULL(s);
	if (!s)
		return;
	UK_TEST_EXPECT_SNUM_EQ(
	    spawn_wait_one(s, yielder_worker, "xc_irq", dst, &irq_ctx), 0);
	msgpool[0].x.fn = xcb;
	msgpool[0].src = xc_self;
	msgpool[0].dst = dst;
	msgpool[0].seq = 0;
	UK_TEST_EXPECT(!uk_lcpu_irqs_disabled());
	rc = uk_xcpu_send(dst, &msgpool[0].x);
	irq_enabled_after = !uk_lcpu_irqs_disabled();
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT(irq_enabled_after);
	msgpool[1].x.fn = xcb;
	msgpool[1].src = xc_self;
	msgpool[1].dst = dst;
	msgpool[1].seq = 1;
	flags = uk_lcpu_save_irqf();
	rc = uk_xcpu_send(dst, &msgpool[1].x);
	UK_ASSERT(uk_lcpu_irqs_disabled());
	uk_lcpu_restore_irqf(flags);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&rx_total[dst], 2, XTEST_TMO), 0);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
	UK_TEST_EXPECT_SNUM_EQ(stop_workers(1), 0);
}

UK_TESTCASE(ukxcpu, test_spsc_fifo)
{
	struct uk_sched *s;
	unsigned int dst;

	xc_setup();
	if (xc_skip_up()) {
		uk_pr_err("ukxcpu: UP image, cross-CPU cases skipped\n");
		UK_TEST_EXPECT(1);
		return;
	}
	dst = (xc_self + 1) % XC_NCPUS;
	s = sched_of(dst);
	UK_TEST_EXPECT_NOT_NULL(s);
	if (!s)
		return;
	UK_TEST_EXPECT_SNUM_EQ(
	    spawn_wait_one(s, yielder_worker, "xc_yld", dst, &spsc_ctx), 0);

	/* The consumer alternates scheduler entry and idle halt, so
	 * both the drain-point route and the coalesced-IPI route are
	 * exercised; either must deliver FIFO.
	 */
	xsend_seq(dst, 0, 0, 200, 2000);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&rx_total[dst], 200, XTEST_TMO), 0);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_dst) == 0);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_load_n(&rx_next[dst][xc_self]), 200);

	UK_TEST_EXPECT_SNUM_EQ(stop_workers(1), 0);
}

UK_TESTCASE(ukxcpu, test_all_to_all)
{
	struct uk_xcpu_stats st0, st1;
	unsigned int nw = 0, cpu;
	__u64 cum;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	uk_store_n(&w_stop, 0);
	uk_store_n(&w_exited, 0);
	uk_store_n(&w_pinned, 0);
	uk_store_n(&a2a_round, 0);
	uk_store_n(&a2a_exit, 0);
	UK_TEST_EXPECT_SNUM_EQ(a2a_spawn(&nw), 0);
	UK_TEST_EXPECT_SNUM_EQ((long)nw, (long)xc_ncpu);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_pinned, (__u64)xc_ncpu, XTEST_TMO),
			       0);

	uk_xcpu_get_stats(&st0);
	uk_store_n(&a2a_round, 1);
	{
		int rc = xwait_u64(&a2a_exit, (__u64)xc_ncpu, XTEST_TMO);

		if (rc)
			uk_pr_err("ukxcpu a2a: senders stuck: exit=%llu/%u\n",
				  (unsigned long long)uk_load_n(&a2a_exit),
				  xc_ncpu);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	}
	cum = (__u64)(xc_ncpu - 1) * A2A_MSGS;
	UK_TEST_EXPECT_SNUM_EQ(a2a_wait_delivery(cum), 0);
	uk_xcpu_get_stats(&st1);

	/* Busy cooperative targets during the burst (workers spin in
	 * their send loop): the transport only kicks targets that arm
	 * a halt, so the per-message IPI ratio must stay below 1 -
	 * asserted here.
	 */
	uk_pr_err("ukxcpu a2a: %llu msgs ipi_sent +%llu ipi_rx +%llu ovf +%llu "
		  "bad_seq +%llu\n",
		  (unsigned long long)cum * xc_ncpu,
		  (unsigned long long)(st1.ipi_sent - st0.ipi_sent),
		  (unsigned long long)(st1.ipi_rx - st0.ipi_rx),
		  (unsigned long long)(st1.overflowed - st0.overflowed),
		  (unsigned long long)uk_load_n(&rx_bad_seq));
	/* Sender-busy time of the round: aggregate send-loop time
	 * across the senders (they run concurrently, one per CPU).
	 * ops/s = msgs x ncpu / sum. [Ticket 004dc02ae4]
	 */
	uk_pr_err("ukxcpu a2a send: %u senders msgs=%llu sender-sum %llu "
		  "ns\n",
		  xc_ncpu, (unsigned long long)(cum * xc_ncpu),
		  (unsigned long long)uk_load_n(&a2a_send_ns));
	UK_TEST_EXPECT(st1.ipi_sent - st0.ipi_sent < cum * xc_ncpu);

	/* Settle every CPU's inbound traffic, then check order. */
	UK_TEST_EXPECT_SNUM_EQ(xdrain_all(), 0);

	{
		unsigned int dst, src, bad = 0;

		UK_TEST_EXPECT(uk_load_n(&rx_bad_dst) == 0);
		UK_TEST_EXPECT(uk_load_n(&rx_bad_src) == 0);
		UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
		for (dst = 0; dst < XC_NCPUS; dst++) {
			if (!uk_cpumask_test_cpu(dst, &xc_onmask))
				continue;
			for (src = 0; src < XC_NCPUS; src++) {
				if (src == dst ||
				    !uk_cpumask_test_cpu(src, &xc_onmask))
					continue;
				if (uk_load_n(&rx_next[dst][src]) != A2A_MSGS) {
					bad++;
					uk_pr_err("ukxcpu a2a: pair[%u][%u] "
						  "next=%u want=%u\n",
						  src, dst,
						  uk_load_n(&rx_next[dst][src]),
						  (unsigned int)A2A_MSGS);
				}
			}
		}
		UK_TEST_EXPECT_SNUM_EQ((long)bad, 0);
	}
	for (cpu = 0; cpu < XC_NCPUS; cpu++)
		if (uk_cpumask_test_cpu(cpu, &xc_onmask))
			UK_TEST_EXPECT(uk_load_n(&rx_total[cpu]) == cum);

	UK_TEST_EXPECT_SNUM_EQ(stop_workers(xc_ncpu), 0);
}

/* Per-CPU stats decomposition. [Ticket 004dc02ae4]
 *
 * Under a concurrent all-to-all round the totals from
 * `uk_xcpu_get_stats()` must equal the sum of the rows from
 * `uk_xcpu_get_cpu_stats()` field by field, and every row must
 * attribute exactly the traffic its CPU moved: each online CPU's
 * `sent` delta is what its pinned producer published, its `drained`
 * delta is what it received (ring plus overflow), and the rows of
 * CPUs that never ran stay zero. The comparison runs after
 * `stop_workers()`: its delivery barrier SEQ_CST-orders every bump
 * before the acks this case waits on, so the deltas are committed,
 * not in flight.
 */
UK_TESTCASE(ukxcpu, test_stats_per_cpu)
{
	struct uk_xcpu_stats st0, st1, c0[XC_NCPUS], c1[XC_NCPUS];
	struct uk_xcpu_stats p0[XC_NCPUS], p1[XC_NCPUS];
	struct uk_xcpu_stats sum;
	unsigned int nw = 0, cpu;
	__u64 cum, h0p, h0c, h1p, h1c;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	{
		struct uk_xcpu_stats dummy;

		UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_get_cpu_stats(XC_NCPUS, &dummy),
				       -EINVAL);
		UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_get_cpu_stats(0, NULL), -EINVAL);
	}
	uk_store_n(&w_stop, 0);
	uk_store_n(&w_exited, 0);
	uk_store_n(&w_pinned, 0);
	uk_store_n(&a2a_round, 0);
	uk_store_n(&a2a_exit, 0);
	UK_TEST_EXPECT_SNUM_EQ(a2a_spawn(&nw), 0);
	UK_TEST_EXPECT_SNUM_EQ((long)nw, (long)xc_ncpu);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_pinned, (__u64)xc_ncpu, XTEST_TMO),
			       0);

	/* Read rows before and after each aggregate: only `halts` moves
	 * after the barrier (idle path, not traffic), so bracket it.
	 * [Ticket 1d3b822b00]
	 */
	for (cpu = 0; cpu < XC_NCPUS; cpu++)
		UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_get_cpu_stats(cpu, &p0[cpu]), 0);
	uk_xcpu_get_stats(&st0);
	for (cpu = 0; cpu < XC_NCPUS; cpu++)
		UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_get_cpu_stats(cpu, &c0[cpu]), 0);

	uk_store_n(&a2a_round, 1);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&a2a_exit, (__u64)xc_ncpu, XTEST_TMO),
			       0);
	cum = (__u64)(xc_ncpu - 1) * A2A_MSGS;
	UK_TEST_EXPECT_SNUM_EQ(a2a_wait_delivery(cum), 0);
	/* Quiescence: workers stopped, every CPU's traffic taken in,
	 * counters final.
	 */
	UK_TEST_EXPECT_SNUM_EQ(stop_workers(xc_ncpu), 0);

	for (cpu = 0; cpu < XC_NCPUS; cpu++)
		UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_get_cpu_stats(cpu, &p1[cpu]), 0);
	uk_xcpu_get_stats(&st1);
	for (cpu = 0; cpu < XC_NCPUS; cpu++)
		UK_TEST_EXPECT_SNUM_EQ(uk_xcpu_get_cpu_stats(cpu, &c1[cpu]), 0);

	/* Sum identity field by field (catches a row missing from the
	 * totals, e.g. an NCPUS bound off by one).
	 */
	sum.sent = sum.overflowed = sum.drained = 0;
	sum.ipi_sent = sum.ipi_rx = sum.halts = 0;
	sum.notify_failed = sum.notify_recovered = 0;
	for (cpu = 0; cpu < XC_NCPUS; cpu++) {
		sum.sent += c1[cpu].sent - c0[cpu].sent;
		sum.overflowed += c1[cpu].overflowed - c0[cpu].overflowed;
		sum.drained += c1[cpu].drained - c0[cpu].drained;
		sum.ipi_sent += c1[cpu].ipi_sent - c0[cpu].ipi_sent;
		sum.ipi_rx += c1[cpu].ipi_rx - c0[cpu].ipi_rx;
		sum.halts += c1[cpu].halts - c0[cpu].halts;
		sum.notify_failed +=
		    c1[cpu].notify_failed - c0[cpu].notify_failed;
		sum.notify_recovered +=
		    c1[cpu].notify_recovered - c0[cpu].notify_recovered;
	}
	h0p = h0c = h1p = h1c = 0;
	for (cpu = 0; cpu < XC_NCPUS; cpu++) {
		h0p += p0[cpu].halts;
		h0c += c0[cpu].halts;
		h1p += p1[cpu].halts;
		h1c += c1[cpu].halts;
	}
	UK_TEST_EXPECT(st1.sent - st0.sent == sum.sent);
	UK_TEST_EXPECT(st1.overflowed - st0.overflowed == sum.overflowed);
	UK_TEST_EXPECT(st1.drained - st0.drained == sum.drained);
	UK_TEST_EXPECT(st1.ipi_sent - st0.ipi_sent == sum.ipi_sent);
	UK_TEST_EXPECT(st1.ipi_rx - st0.ipi_rx == sum.ipi_rx);
	/* `halts` is bumped by the idle path (uk_xcpu_halt_pre), not the
	 * transport, so unlike the delivery-driven fields it keeps advancing
	 * after stop_workers(): an exact delta match across two independent
	 * read passes (get_stats sums the rows in its own loop, the rows are
	 * read again here) is unsound once idle CPUs actually halt. Check the
	 * aggregate delta as a monotonic range bracketed by the row reads on
	 * either side of each aggregate read: [h1p-h0c, h1c-h0p]. A lost or
	 * double-counted row still falls outside it.
	 * [Ticket 8d3389743a]
	 *
	 * Write the bracket without unsigned subtraction on either
	 * side: with __u64 counters, `a - b >= c - d` silently wraps if
	 * a counter ever regressed (which is exactly the bug class this
	 * check exists to catch), and a wrapped lower bound passes
	 * vacuously. The rows and the aggregate are monotone across
	 * their read passes, so check the monotonicity explicitly and
	 * compare the equivalent integer relation via cross-addition,
	 * whose 2^64 headroom no realistic halt count reaches.
	 * [Ticket 7b247c4eac]
	 */
	UK_TEST_EXPECT(st1.halts >= st0.halts && h1p >= h0c &&
		       h1c >= h0p);
	UK_TEST_EXPECT(st1.halts + h0c >= st0.halts + h1p &&
		       st1.halts + h0p <= st0.halts + h1c);
	UK_TEST_EXPECT(st1.notify_failed - st0.notify_failed ==
		       sum.notify_failed);
	UK_TEST_EXPECT(st1.notify_recovered - st0.notify_recovered ==
		       sum.notify_recovered);

	/* Attribution: rows say who did what. */
	for (cpu = 0; cpu < XC_NCPUS; cpu++) {
		__u64 d_sent = c1[cpu].sent - c0[cpu].sent;
		__u64 d_drained = c1[cpu].drained - c0[cpu].drained;
		__u64 d_ovf = c1[cpu].overflowed - c0[cpu].overflowed;

		uk_pr_err("ukxcpu statsum: cpu%u on=%d sent %llu drained %llu "
			  "ovf %llu\n",
			  cpu, uk_cpumask_test_cpu(cpu, &xc_onmask) ? 1 : 0,
			  (unsigned long long)d_sent,
			  (unsigned long long)d_drained,
			  (unsigned long long)d_ovf);
		if (uk_cpumask_test_cpu(cpu, &xc_onmask)) {
			/* Producer side: every published message is
			 * counted once, into `sent` (ring) or
			 * `overflowed` (list). Consumer side: every
			 * received message was dequeued on this row.
			 */
			UK_TEST_EXPECT(d_sent + d_ovf == cum);
			UK_TEST_EXPECT(d_drained == cum);
		} else {
			UK_TEST_EXPECT(d_sent == 0);
			UK_TEST_EXPECT(d_drained == 0);
			UK_TEST_EXPECT(d_ovf == 0);
			UK_TEST_EXPECT(c1[cpu].ipi_sent == c0[cpu].ipi_sent);
		}
	}
	/* Every published message - ring-published or overflowed -
	 * was dequeued for execution by quiescence.
	 */
	UK_TEST_EXPECT(st1.drained - st0.drained ==
		       (st1.sent - st0.sent) +
			   (st1.overflowed - st0.overflowed));
	uk_pr_err(
	    "ukxcpu statsum: %llu sent, %llu ovf, %llu drained, rows=%u ok\n",
	    (unsigned long long)(st1.sent - st0.sent),
	    (unsigned long long)(st1.overflowed - st0.overflowed),
	    (unsigned long long)(st1.drained - st0.drained), xc_ncpu);

	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
}

UK_TESTCASE(ukxcpu, test_ring_full_overflow)
{
#define RF_BURST (CONFIG_LIBUKXCPU_RING_SIZE + 16)
	struct uk_xcpu_stats st0, st1;
	struct uk_sched *s;
	unsigned int dst;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	dst = (xc_self + 1) % XC_NCPUS;
	s = sched_of(dst);
	UK_TEST_EXPECT_NOT_NULL(s);
	if (!s)
		return;
	uk_store_n(&rf_go, 0);
	uk_store_n(&rf_ready, 0);
	UK_TEST_EXPECT_SNUM_EQ(
	    spawn_wait_one(s, rfspec_worker, "xc_rfs", dst, &rf_ctx), 0);
	/* Wait for the worker to confirm its spin phase: from here on
	 * the target provably has no drain point (no schedule(), no
	 * halt: the halt intent is never armed while a thread runs),
	 * so the pair ring must fill and the overflow must take the
	 * rest, counted, with nothing delivered yet.
	 */
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&rf_ready, 1, XTEST_TMO), 0);

	uk_xcpu_get_stats(&st0);
	xsend_seq(dst, 0, 0, RF_BURST, 0);
	uk_xcpu_get_stats(&st1);
	UK_TEST_EXPECT_SNUM_EQ((long)(st1.sent - st0.sent),
			       (long)CONFIG_LIBUKXCPU_RING_SIZE);
	UK_TEST_EXPECT_SNUM_EQ((long)(st1.overflowed - st0.overflowed),
			       (long)(RF_BURST - CONFIG_LIBUKXCPU_RING_SIZE));
	UK_TEST_EXPECT_SNUM_EQ((long)uk_load_n(&rx_total[dst]), 0);
	/* The target is busy, not halted: zero IPIs. */
	UK_TEST_EXPECT_SNUM_EQ((long)(st1.ipi_sent - st0.ipi_sent), 0);

	/* Release: the worker's first yield enters schedule(), which
	 * must take the whole burst out in per-pair FIFO order -
	 * ring first, overflow list second.
	 */
	uk_store_n(&rf_go, 1);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&rx_total[dst], RF_BURST, XTEST_TMO),
			       0);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_load_n(&rx_next[dst][xc_self]),
			       (long)RF_BURST);

	UK_TEST_EXPECT_SNUM_EQ(stop_workers(1), 0);
#undef RF_BURST
}

/* ---- PAL notification-failure recovery --------------------------- */

/* Fault injection backing `xcpu_raise()` in xcpu.c (consulted only
 * when CONFIG_LIBUKXCPU_TEST builds the hook in): the next raise
 * attempt reports -EBUSY without touching the ICR, simulating the
 * PAL refusing the command after the message was published and the
 * halt token consumed. The transport must still deliver.
 */
static volatile int inj_armed;

int uk_xcpu_test_ipi_fail(void)
{
	if (uk_load_n(&inj_armed) > 0) {
		uk_store_n(&inj_armed, uk_load_n(&inj_armed) - 1);
		return 1;
	}
	return 0;
}

#if CONFIG_LIBUKXCPU_TEST
#define IPIF_ROUNDS 8
#define IPIF_BURST 16
#define IPIF_POOLBASE 5120 /* distinct from the other cases' slots */

static volatile int ipif_go;
static volatile __u64 ipif_done, ipif_armed;
static unsigned int ipif_seqbase;
static struct wctx ipif_ctx;

static __noreturn void ipif_worker(void *argp __maybe_unused)
{
	unsigned int i;

	uk_fetch_add(&w_pinned, 1);
	for (;;) {
		while (!uk_load_n(&ipif_go) && !uk_load_n(&w_stop))
			uk_sched_thread_sleep(100000LL);
		if (uk_load_n(&w_stop))
			break;
		/* Only fault-inject when the target's halt intent is
		 * actually armed: otherwise no raise is attempted at
		 * all and the injection would leak into a later case.
		 */
		for (i = 0; i < 2000000U && !uk_xcpu_target_halting(xc_self);
		     i++)
			uk_arch_spinwait();
		if (uk_xcpu_target_halting(xc_self)) {
			uk_fetch_add(&ipif_armed, 1);
			uk_store_n(&inj_armed, 1);
		}
		xsend_seq(xc_self, IPIF_POOLBASE + ipif_seqbase, ipif_seqbase,
			  IPIF_BURST, 0);
		uk_store_n(&inj_armed, 0);
		uk_store_n(&ipif_go, 0);
		uk_fetch_add(&ipif_done, 1);
	}
	uk_fetch_add_relax(&w_exited, 1);
	uk_thread_exit();
}

/* A -EBUSY after publish and halt-token consumption must not strand a
 * message on a halted target: the durable pending bit plus the
 * producer's deferred wake retry must deliver every round, in order,
 * within the barrier timeout. N rounds, target halted at publish time.
 */
UK_TESTCASE(ukxcpu, test_ipi_send_failure_recovery)
{
	struct uk_xcpu_stats st0, st1;
	struct uk_sched *s;
	unsigned int prod, rounds, armed_rounds;
	__u64 nf_d = 0, rec_d = 0, ipi_d = 0;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	prod = (xc_self + 1) % XC_NCPUS;
	s = sched_of(prod);
	UK_TEST_EXPECT_NOT_NULL(s);
	if (!s)
		return;
	uk_store_n(&ipif_go, 0);
	uk_store_n(&ipif_done, 0);
	uk_store_n(&ipif_armed, 0);
	uk_store_n(&inj_armed, 0);
	uk_store_n(&w_stop, 0);
	uk_store_n(&w_exited, 0);
	uk_store_n(&w_pinned, 0);
	UK_TEST_EXPECT_NOT_NULL(spawn_pinned(s, ipif_worker, &ipif_ctx,
					     "xc_ipif", prod, &ipif_ctx));
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_pinned, 1, XTEST_TMO), 0);

	for (rounds = 0; rounds < IPIF_ROUNDS; rounds++) {
		__u64 want = (__u64)(rounds + 1) * IPIF_BURST;

		ipif_seqbase = rounds * IPIF_BURST;
		uk_xcpu_get_stats(&st0);
		uk_store_n(&ipif_go, 1);
		/* Block main: the idle loop arms and halts; the
		 * producer floods into the halt window with the PAL
		 * raise forced to fail for the episode's first send.
		 */
		uk_sched_thread_sleep(20000000LL);
		{
			int rc1 =
			    xwait_u64(&ipif_done, (__u64)rounds + 1, XTEST_TMO);
			int rc2 =
			    xwait_u64(&rx_total[xc_self], want, XTEST_TMO);

			if (rc1 || rc2)
				uk_pr_err(
				    "ukxcpu ipif: r%u stuck rc1=%d rc2=%d "
				    "done=%llu rx=%llu want=%llu inj=%d\n",
				    rounds, rc1, rc2,
				    (unsigned long long)uk_load_n(&ipif_done),
				    (unsigned long long)uk_load_n(
					&rx_total[xc_self]),
				    (unsigned long long)want,
				    uk_load_n(&inj_armed));
			UK_TEST_EXPECT_SNUM_EQ(rc1, 0);
			UK_TEST_EXPECT_SNUM_EQ(rc2, 0);
		}
		uk_xcpu_get_stats(&st1);
		nf_d += st1.notify_failed - st0.notify_failed;
		rec_d += st1.notify_recovered - st0.notify_recovered;
		ipi_d += st1.ipi_sent - st0.ipi_sent;
	}
	armed_rounds = (unsigned int)uk_load_n(&ipif_armed);
	uk_pr_err("ukxcpu ipif: %u x burst %d into halted CPU -> armed %u "
		  "notify_failed +%llu notify_recovered +%llu ipi_sent +%llu\n",
		  IPIF_ROUNDS, IPIF_BURST, armed_rounds,
		  (unsigned long long)nf_d, (unsigned long long)rec_d,
		  (unsigned long long)ipi_d);
	/* The halt windows were real (observed at least half the
	 * rounds), every forced failure was recovered by a deferred
	 * retry, and delivery stayed FIFO.
	 */
	UK_TEST_EXPECT(armed_rounds * 2 >= IPIF_ROUNDS);
	UK_TEST_EXPECT(nf_d >= 1);
	UK_TEST_EXPECT(rec_d >= nf_d);
	UK_TEST_EXPECT(ipi_d >= rec_d);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_load_n(&rx_next[xc_self][prod]),
			       (long)(IPIF_ROUNDS * IPIF_BURST));

	uk_store_n(&w_stop, 1);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_exited, 1, XTEST_TMO), 0);
	uk_xcpu_drain_self();
}
#endif /* CONFIG_LIBUKXCPU_TEST */

/* ---- true 2-core contention: saturated rings both directions ----- */

#define SAT_BURST (4 * CONFIG_LIBUKXCPU_RING_SIZE)
#define SAT_ROUNDS 8
#define SAT_POOLBASE 6144 /* 2 workers x SAT_BURST slots */

static volatile unsigned int sat_round;
static volatile __u64 sat_ready;
static volatile __u64 sat_done;
/* Burst wall-time evidence: summed per-worker xsend windows across all
 * rounds (workers overlap, so this is sender-busy time, not wall
 * span). [Ticket 004dc02ae4]
 */
static volatile __u64 sat_burst_ns;

/* `peer` is the other worker's CPU: each worker floods the other 4x
 * over ring capacity with no yield in between, so the pair ring
 * provably fills and the counted overflow list takes the rest -
 * simultaneously in both directions. Slots are recycled only after
 * the round barrier proved the previous round was consumed.
 *
 * The bursts ride a worker-side gate at BOTH ends: each worker
 * announces itself in `sat_ready` and spins yield-free until both
 * are announced, bursts, then - after publishing `sat_done` - spins
 * yield-free again until the peer's burst ended too. No worker
 * reaches a schedule entry between the gates, so the consumer of a
 * burst cannot drain mid-burst: each pair ring starts every round
 * empty and stays static while pushed into, making the per-round
 * overflow exactly 2 x (SAT_BURST - ring size) on every host.
 *
 * Both ends matter. With only an entry gate, the faster worker's
 * sleep-wait yields (draining its own ring) while the slower peer is
 * still bursting, handing it fresh ring slots and stealing counted
 * overflow - observed on a loaded host as ovf +3053/3072 and a
 * FAILFAST crash of the exact-bound assert.
 *
 * Without any gate a host-speed-dependent sleep cadence of an
 * unrelated same-CPU thread (e.g. the persistent drain worker's
 * 1 ms wake) can interleave schedule entries between the sender's
 * pushes and turn the overflow criterion into a coin flip (observed
 * on a quiet host as ovf +0).
 *
 * The gate cannot be main-released: worker A is pinned to main's CPU
 * (that is the 2-core scenario), and a spinning thread on the
 * cooperative scheduler never yields, so main could not wake up to
 * open the gate. With the worker-side handshake the spinning windows
 * are bounded by the peer's <= 1 ms wake and by the peer's (symmetric)
 * burst, after which both workers publish and yield again.
 */
struct sat_wctx {
	struct wctx w;
	unsigned int peer;
};
static struct sat_wctx sat_ctx[XC_NCPUS];

static __noreturn void sat_worker(void *argp)
{
	struct sat_wctx *c = argp;
	unsigned int seen = 0;
	__nsec t0;

	uk_fetch_add(&w_pinned, 1);
	while (!uk_load_n(&w_stop)) {
		while (uk_load_n(&sat_round) == seen && !uk_load_n(&w_stop))
			uk_sched_thread_sleep(100000LL);
		if (uk_load_n(&w_stop))
			break;
		seen = uk_load_n(&sat_round);
		/* Worker gate: announce, then spin yield-free until
		 * both workers are in (see the comment above).
		 */
		uk_fetch_add(&sat_ready, 1);
		while (uk_load_n(&sat_ready) < 2 && !uk_load_n(&w_stop))
			uk_arch_spinwait();
		if (uk_load_n(&w_stop))
			break;
		t0 = ukplat_monotonic_clock();
		xsend_seq(c->peer, c->w.poolbase, (seen - 1) * SAT_BURST,
			  SAT_BURST, 0);
		uk_fetch_add_relax(&sat_burst_ns,
				   ukplat_monotonic_clock() - t0);
		uk_fetch_add(&sat_done, 1);
		/* Exit gate: the first finisher spins until the peer's
		 * burst ended too, so nobody drains a ring that is
		 * still being pushed into (see the comment above).
		 */
		while (uk_load_n(&sat_done) < 2 && !uk_load_n(&w_stop))
			uk_arch_spinwait();
	}
	uk_fetch_add(&w_exited, 1);
	uk_thread_exit();
}

UK_TESTCASE(ukxcpu, test_two_cpu_saturation)
{
	struct uk_xcpu_stats st0, st1;
	unsigned int ca = XC_NCPUS, cb = XC_NCPUS, cpu, idx = 0, round;
	int rc = 0;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	for (cpu = 0; cpu < XC_NCPUS && idx < 2; cpu++) {
		if (!uk_cpumask_test_cpu(cpu, &xc_onmask))
			continue;
		if (idx == 0)
			ca = cpu;
		else
			cb = cpu;
		idx++;
	}
	UK_TEST_EXPECT_SNUM_EQ((long)ca, (long)0);
	UK_TEST_EXPECT_SNUM_EQ((long)cb, (long)1);
	uk_store_n(&w_stop, 0);
	uk_store_n(&w_exited, 0);
	uk_store_n(&w_pinned, 0);
	uk_store_n(&sat_round, 0);
	uk_store_n(&sat_ready, 0);
	uk_store_n(&sat_done, 0);
	uk_store_n(&sat_burst_ns, 0);
	sat_ctx[ca].peer = cb;
	sat_ctx[cb].peer = ca;
	sat_ctx[ca].w.poolbase = SAT_POOLBASE;
	sat_ctx[cb].w.poolbase = SAT_POOLBASE + SAT_BURST;
	sat_ctx[ca].w.cpu = ca;
	sat_ctx[cb].w.cpu = cb;
	UK_TEST_EXPECT_NOT_NULL(spawn_pinned(sched_of(ca), sat_worker,
					     &sat_ctx[ca], "xc_sat_a", ca,
					     &sat_ctx[ca].w));
	UK_TEST_EXPECT_NOT_NULL(spawn_pinned(sched_of(cb), sat_worker,
					     &sat_ctx[cb], "xc_sat_b", cb,
					     &sat_ctx[cb].w));
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_pinned, 2, XTEST_TMO), 0);

	uk_xcpu_get_stats(&st0);
	for (round = 1; round <= SAT_ROUNDS; round++) {
		uk_store_n(&sat_done, 0);
		uk_store_n(&sat_ready, 0);
		uk_store_n(&sat_round, round);
		if (xwait_u64(&sat_done, 2, XTEST_TMO)) {
			uk_pr_err("ukxcpu sat: r%u senders stuck done=%llu\n",
				  round,
				  (unsigned long long)uk_load_n(&sat_done));
			rc = -1;
			break;
		}
		/* Barrier: every CPU takes in its inbound traffic,
		 * then the receiver counters are final.
		 */
		if (xdrain_all()) {
			rc = -2;
			break;
		}
		if (uk_load_n(&rx_total[ca]) != (__u64)round * SAT_BURST ||
		    uk_load_n(&rx_total[cb]) != (__u64)round * SAT_BURST) {
			uk_pr_err("ukxcpu sat: r%u rx cpu%u=%llu cpu%u=%llu "
				  "want=%llu\n",
				  round, ca,
				  (unsigned long long)uk_load_n(&rx_total[ca]),
				  cb,
				  (unsigned long long)uk_load_n(&rx_total[cb]),
				  (unsigned long long)round * SAT_BURST);
			rc = -3;
			break;
		}
	}
	uk_xcpu_get_stats(&st1);
	uk_pr_err("ukxcpu sat: %u x %u msgs both ways -> ovf +%llu sent +%llu "
		  "bad_seq +%llu rc=%d\n",
		  SAT_ROUNDS, SAT_BURST,
		  (unsigned long long)(st1.overflowed - st0.overflowed),
		  (unsigned long long)(st1.sent - st0.sent),
		  (unsigned long long)uk_load_n(&rx_bad_seq), rc);
	/* Sender-busy time over all rounds: 2 workers x SAT_ROUNDS
	 * bursts of SAT_BURST sends. ops/s = msgs x workers / sum.
	 * [Ticket 004dc02ae4]
	 */
	uk_pr_err("ukxcpu sat burst: %u bursts of %u, sender-sum %llu ns\n",
		  SAT_ROUNDS * 2, SAT_BURST,
		  (unsigned long long)uk_load_n(&sat_burst_ns));
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	/* Both directions saturated their rings every round: the
	 * spin gate guarantees the peer cannot drain mid-burst, so
	 * each pair must overflow (SAT_BURST - ring size) messages
	 * per round on every host.
	 */
	UK_TEST_EXPECT(st1.overflowed - st0.overflowed >=
		       (__u64)SAT_ROUNDS * 2 *
			   (SAT_BURST - CONFIG_LIBUKXCPU_RING_SIZE));
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_dst) == 0);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_src) == 0);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_load_n(&rx_next[ca][cb]),
			       (long)(SAT_ROUNDS * SAT_BURST));
	UK_TEST_EXPECT_SNUM_EQ((long)uk_load_n(&rx_next[cb][ca]),
			       (long)(SAT_ROUNDS * SAT_BURST));

	UK_TEST_EXPECT_SNUM_EQ(stop_workers(2), 0);
}

/* ---- IPI coalescing against the halting CPU ---------------------- */

/* Architecture of this fork: an AP's init context is permanently
 * runnable (ukboot marks it RUNNABLE and uk_secondary_entry
 * busy-yields), so pick always finds `prev` runnable and the
 * schedcoop idle loop - and with it the pre-halt hook that arms the
 * halt intent - only ever runs on a CPU whose root thread actually
 * blocks: the boot CPU. APs take in inbound traffic on the
 * schedule-entry drain of their constant init yields instead (that
 * is why every other case delivers promptly). The coalesced-IPI
 * wake-up path is therefore exercised against the boot CPU: this
 * case blocks main (the idle loop halts) while a pinned producer on
 * a remote CPU watches uk_xcpu_target_halting() and floods a full
 * burst into the halt window.
 */
#define COAL_BURST 64
#define COAL_ROUNDS 16
#define COAL_POOLBASE 4096 /* remote from all other cases' slots */

static volatile int pr_go;
static volatile __u64 pr_done, pr_armed;
static unsigned int pr_seqbase;
static struct wctx pr_ctx;

static __noreturn void prod_worker(void *argp __maybe_unused)
{
	unsigned int i;

	uk_fetch_add(&w_pinned, 1);
	for (;;) {
		while (!uk_load_n(&pr_go) && !uk_load_n(&w_stop))
			uk_sched_thread_sleep(100000LL);
		if (uk_load_n(&w_stop))
			break;
		/* Watch for the target's armed halt intent: the
		 * idle loop arms it just before halting, and the
		 * flag stays set across the halt. Spin-bounded to
		 * tens of ms; a miss only makes the episode ride
		 * the deadline wake instead of the IPI.
		 */
		for (i = 0; i < 2000000U && !uk_xcpu_target_halting(xc_self);
		     i++)
			uk_arch_spinwait();
		if (uk_xcpu_target_halting(xc_self))
			uk_fetch_add(&pr_armed, 1);
		xsend_seq(xc_self, COAL_POOLBASE + pr_seqbase, pr_seqbase,
			  COAL_BURST, 0);
		uk_store_n(&pr_go, 0);
		uk_fetch_add(&pr_done, 1);
	}
	uk_fetch_add_relax(&w_exited, 1);
	uk_thread_exit();
}

UK_TESTCASE(ukxcpu, test_ipi_coalescing)
{
	struct uk_xcpu_stats st0, st1;
	struct uk_sched *s;
	unsigned int prod, rounds, armed_rounds;
	__u64 ipi_d = 0, ipirx_d = 0;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	prod = (xc_self + 1) % XC_NCPUS;
	s = sched_of(prod);
	UK_TEST_EXPECT_NOT_NULL(s);
	if (!s)
		return;
	uk_store_n(&pr_go, 0);
	uk_store_n(&pr_done, 0);
	uk_store_n(&pr_armed, 0);
	uk_store_n(&w_stop, 0);
	uk_store_n(&w_exited, 0);
	uk_store_n(&w_pinned, 0);
	UK_TEST_EXPECT_NOT_NULL(
	    spawn_pinned(s, prod_worker, &pr_ctx, "xc_prod", prod, &pr_ctx));
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_pinned, 1, XTEST_TMO), 0);

	/* Episodes: arm-and-flood from the producer while this
	 * thread blocks. The first send of an episode meets the
	 * armed halt and raises the one coalesced IPI; the rest
	 * of the burst rides that wake (post-halt drains and
	 * schedule entries), so a handful of notifications must
	 * cover 64 messages - never one IPI per message.
	 */
	for (rounds = 0; rounds < COAL_ROUNDS; rounds++) {
		__u64 want = (__u64)(rounds + 1) * COAL_BURST;

		pr_seqbase = rounds * COAL_BURST;
		uk_xcpu_get_stats(&st0);
		uk_store_n(&pr_go, 1);
		/* Leaving the CPU is what lets the idle loop arm
		 * and halt: block main through its scheduler.
		 */
		uk_sched_thread_sleep(20000000LL);
		{
			int rc1 =
			    xwait_u64(&pr_done, (__u64)rounds + 1, XTEST_TMO);
			int rc2 =
			    xwait_u64(&rx_total[xc_self], want, XTEST_TMO);

			if (rc1 || rc2)
				uk_pr_err(
				    "ukxcpu coal: r%u stuck rc1=%d rc2=%d "
				    "pr=%llu rx=%llu want=%llu\n",
				    rounds, rc1, rc2,
				    (unsigned long long)uk_load_n(&pr_done),
				    (unsigned long long)uk_load_n(
					&rx_total[xc_self]),
				    (unsigned long long)want);
			UK_TEST_EXPECT_SNUM_EQ(rc1, 0);
			UK_TEST_EXPECT_SNUM_EQ(rc2, 0);
		}
		uk_xcpu_get_stats(&st1);
		ipi_d += st1.ipi_sent - st0.ipi_sent;
		ipirx_d += st1.ipi_rx - st0.ipi_rx;
	}
	armed_rounds = (unsigned int)uk_load_n(&pr_armed);
	uk_pr_err("ukxcpu coalesce: %u x burst %d into halted CPU -> armed %u "
		  "ipi_sent +%llu ipi_rx +%llu\n",
		  COAL_ROUNDS, COAL_BURST, armed_rounds,
		  (unsigned long long)ipi_d, (unsigned long long)ipirx_d);
	/* The halt window is real (the producer saw it most
	 * rounds) and it is used (IPIs were raised and taken),
	 * with a coalescing ratio far under one per message.
	 */
	UK_TEST_EXPECT(armed_rounds * 2 >= COAL_ROUNDS);
	UK_TEST_EXPECT(ipi_d >= 1);
	UK_TEST_EXPECT(ipi_d < (__u64)COAL_BURST * COAL_ROUNDS / 2);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);
	UK_TEST_EXPECT_SNUM_EQ((long)uk_load_n(&rx_next[xc_self][prod]),
			       (long)(COAL_ROUNDS * COAL_BURST));

	uk_store_n(&w_stop, 1);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_exited, 1, XTEST_TMO), 0);
	uk_xcpu_drain_self();
}

/* ---- p99 handoff latency against a busy target ------------------ */

#define P99_MSGS 512
static volatile __s64 p99_lat[P99_MSGS];

static void xcb_lat(struct uk_xcpu_msg *xm)
{
	struct xmsg *m = __containerof(xm, struct xmsg, x);

	uk_store_n(&p99_lat[m->seq], ukplat_monotonic_clock() - m->t0);
	xcb(xm);
}

UK_TESTCASE(ukxcpu, test_p99_busy_target)
{
	struct uk_sched *s;
	unsigned int dst, i, j;
	__s64 v;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	dst = (xc_self + 1) % XC_NCPUS;
	s = sched_of(dst);
	UK_TEST_EXPECT_NOT_NULL(s);
	if (!s)
		return;
	uk_store_n(&bp_stop, 0);
	uk_store_n(&bp_exited, 0);
	uk_store_n(&bp_cycles, 0);
	UK_TEST_EXPECT_SNUM_EQ(
	    spawn_wait_one(s, busy_worker, "xc_busy", dst, &bp_ctx), 0);
	uk_sched_thread_sleep(1000000LL);

	/* Measurement: clock delta from enqueue (t0 stamped just
	 * before uk_xcpu_send) to the callback executing on the
	 * target. Bound mechanism: the target's next schedule() entry
	 * - the busy worker's cadence is ~100 us crunch + ~50 us
	 * parked, so the expected worst case is one cadence period
	 * plus wake noise. (A never-yielding spinner on a cooperative
	 * scheduler has no bound; that is a scheduler property and
	 * documented with the transport.)
	 */
	for (i = 0; i < P99_MSGS; i++) {
		struct xmsg *m = &msgpool[i];

		m->x.fn = xcb_lat;
		m->x.arg = NULL;
		m->src = xc_self;
		m->dst = dst;
		m->seq = i;
		m->t0 = ukplat_monotonic_clock();
		UK_ASSERT(uk_xcpu_send(dst, &m->x) == 0);
		/* Pace the arrivals slower than the target cadence so
		 * the ring never fills: the number then measures the
		 * drain bound, not queueing.
		 */

		{
			__nsec tend = m->t0 + 25000LL;

			while (ukplat_monotonic_clock() < tend)
				uk_arch_spinwait();
		}
	}
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&rx_total[dst], P99_MSGS, XTEST_TMO),
			       0);
	UK_TEST_EXPECT(uk_load_n(&rx_bad_seq) == 0);

	/* Insertion sort of the samples (512 entries). */
	for (i = 1; i < P99_MSGS; i++) {
		v = uk_load_n(&p99_lat[i]);
		for (j = i; j > 0 && uk_load_n(&p99_lat[j - 1]) > v; j--)
			p99_lat[j] = p99_lat[j - 1];
		p99_lat[j] = v;
	}
	uk_pr_err("ukxcpu p99: %d handoffs to busy target p50 %lld ns p99 %lld "
		  "ns max %lld ns yields %llu\n",
		  P99_MSGS, (long long)uk_load_n(&p99_lat[P99_MSGS / 2]),
		  (long long)uk_load_n(&p99_lat[P99_MSGS * 99 / 100]),
		  (long long)uk_load_n(&p99_lat[P99_MSGS - 1]),
		  (unsigned long long)uk_load_n(&bp_cycles));
	/* Bound check: one cadence period (~150 us) plus generous
	 * hypervisor noise; 5 ms is a hard regression tripwire.
	 */
	UK_TEST_EXPECT(uk_load_n(&p99_lat[P99_MSGS * 99 / 100]) < 5000000LL);

	uk_store_n(&bp_stop, 1);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&bp_exited, 1, XTEST_TMO), 0);
	UK_TEST_EXPECT_SNUM_EQ(xdrain_all(), 0);
}

#if CONFIG_LIBUKXCPU_SOAK_SECS > 0
UK_TESTCASE(ukxcpu, test_soak_all_to_all)
{
	__nsec deadline, t_print, t0;
	unsigned int nw = 0, round = 0, cpu;
	__u64 cum;

	xc_setup();
	if (xc_skip_up()) {
		UK_TEST_EXPECT(1);
		return;
	}
	uk_store_n(&w_stop, 0);
	uk_store_n(&w_exited, 0);
	uk_store_n(&w_pinned, 0);
	uk_store_n(&a2a_round, 0);
	uk_store_n(&a2a_exit, 0);
	UK_TEST_EXPECT_SNUM_EQ(a2a_spawn(&nw), 0);
	UK_TEST_EXPECT_SNUM_EQ(xwait_u64(&w_pinned, (__u64)xc_ncpu, XTEST_TMO),
			       0);

	t0 = ukplat_monotonic_clock();
	deadline = t0 + (__nsec)CONFIG_LIBUKXCPU_SOAK_SECS * 1000000000LL;
	t_print = t0 + 30000000000LL;

	while (ukplat_monotonic_clock() < deadline) {
		round++;
		uk_store_n(&a2a_exit, 0);
		uk_store_n(&a2a_round, round);
		UK_TEST_EXPECT_SNUM_EQ(
		    xwait_u64(&a2a_exit, (__u64)xc_ncpu, XTEST_TMO), 0);
		cum = (__u64)round * (xc_ncpu - 1) * A2A_MSGS;
		UK_TEST_EXPECT_SNUM_EQ(a2a_wait_delivery(cum), 0);

		if (ukplat_monotonic_clock() >= t_print) {
			struct uk_xcpu_stats st;

			uk_xcpu_get_stats(&st);
			t_print += 30000000000LL;
			uk_pr_err(
			    "ukxcpu soak: %llu s rounds %u msgs_per_dst %llu "
			    "ovf %llu ipi_sent %llu bad_seq %llu\n",
			    (unsigned long long)((ukplat_monotonic_clock() -
						  t0) /
						 1000000000LL),
			    round, (unsigned long long)cum,
			    (unsigned long long)st.overflowed,
			    (unsigned long long)st.ipi_sent,
			    (unsigned long long)uk_load_n(&rx_bad_seq));
		}
	}

	cum = (__u64)round * (xc_ncpu - 1) * A2A_MSGS;
	UK_TEST_EXPECT_SNUM_EQ(xdrain_all(), 0);
	for (cpu = 0; cpu < XC_NCPUS; cpu++)
		if (uk_cpumask_test_cpu(cpu, &xc_onmask))
			UK_TEST_EXPECT(uk_load_n(&rx_total[cpu]) == cum);
	UK_TEST_EXPECT_SNUM_EQ(a2a_order_ok(round * A2A_MSGS), 0);
	uk_pr_err("ukxcpu soak: %u rounds x %u CPUs clean over %d s\n", round,
		  xc_ncpu, CONFIG_LIBUKXCPU_SOAK_SECS);

	UK_TEST_EXPECT_SNUM_EQ(stop_workers(xc_ncpu), 0);
}
#endif /* CONFIG_LIBUKXCPU_SOAK_SECS > 0 */

uk_testsuite_register(ukxcpu, NULL);