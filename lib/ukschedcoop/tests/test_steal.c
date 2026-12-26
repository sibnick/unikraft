/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Work-stealing regression cases [Ticket 839d290d].
 *
 * The hardware bisection of ticket cd32a82a39 put the ENA sustained-load
 * datapath death on the schedcoop work-stealing machinery: with the
 * victim set left wide open (kernel threads stealable) the steal moves
 * per-CPU datapath threads onto foreign cores; with a victim relinked
 * inside the dequeue->move window the queued-state contract trips the
 * `uk_sched_thread_steal_to` assert. These cases pin the two halves of
 * the fix:
 *
 *   1. victim set: kernel threads must never be stolen (they own
 *      per-CPU datapath state); posix-LIVE opt-in threads must still
 *      be stolen, or the starvation rescue this feature exists for is
 *      silently regressed;
 *   2. steal vs affinity relink: high-rate `uk_sched_thread_setaffinity`
 *      churn against threads that the steal machinery is actively moving
 *      must keep every thread progressing (no lost wake, no queued-state
 *      assert - FAILFAST turns any kernel assert into a test failure);
 *   3. the same churn class at the unpaced rate (case 4, [Ticket
 *      51cd10e3a2]): a thread self-repinning to a single-CPU mask that
 *      excludes the CPU it runs on, driving the hand-off and deferral
 *      machinery every schedule point - the ~270k setaffinity/s class
 *      that tripped the `runq_requeue` queued assert on the
 *      deferral/requeue path (not reproducible on the current tip;
 *      pinned as a rate-bound regression gate).
 *
 * The probe pattern: a non-yielding hog occupies the home CPU; a probe
 * thread blocks on it and is woken by a foreign CPU ~20 ms into the hog,
 * so the wake lands the probe on the stalled home run queue - exactly
 * the backlog the steal machinery takes. Which CPU the probe resumes on
 * answers the only question cases 1-2 ask. Cross-CPU timing is coarse
 * by construction: the steal trigger is a 1 ms stall detector with
 * 20 us/10 ms retries, so the ~230 ms window behind the hog is orders
 * of magnitude wider than anything that could race. The cases skip
 * cleanly when fewer than two schedulers are started; -2 from a round
 * marks a harness/setup failure, not a steal verdict.
 */

#include <string.h>

#include <uk/test.h>
#include <uk/atomic.h>
#include <uk/cpumask.h>
#include <uk/print.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/thread.h>
#include <uk/plat/time.h>

#ifndef UK_STEAL_ROUNDS
#define UK_STEAL_ROUNDS 3
#endif
#ifndef UK_STEAL_CHURN_REPIN
#define UK_STEAL_CHURN_REPIN 1
#endif
#ifndef UK_STEAL_CHURN_NS
#define UK_STEAL_CHURN_NS (10000000000ULL) /* churn window, 10 s */
#endif
#ifndef UK_STEAL_CHURN_VICTIMS
#define UK_STEAL_CHURN_VICTIMS 3
#endif
#ifndef UK_STEAL_T_HOG_NS
#define UK_STEAL_T_HOG_NS (250000000LL) /* 250 ms non-yielding hog */
#endif
#define UK_STEAL_T_SLICE_NS (50000000LL) /* 50 ms driver poll slice */
#ifndef UK_STEAL_T_DEADLINE_NS
#define UK_STEAL_T_DEADLINE_NS (1500000000LL) /* 1.5 s watchdog */
#endif
#ifndef UK_STEAL_HAMMER_NS
#define UK_STEAL_HAMMER_NS (3000000000ULL) /* hammer window, 3 s */
#endif

/* First started scheduler other than `s`, or NULL on a UP image. */
static struct uk_sched *uk_steal_other_sched(struct uk_sched *s)
{
	struct uk_sched *x;

	for (x = uk_sched_head; x; x = x->next)
		if (x != s && x->is_started && x->cpu_id >= 0 &&
		    x->cpu_id != s->cpu_id)
			return x;
	return NULL;
}

/* A thread that does not yield for UK_STEAL_T_HOG_NS: drives the home
 * CPU past the stall detector so the backlog behind it is stealable.
 */
struct uk_steal_hog {
	__u64 t0;
	volatile int started;
	volatile int done;
};

static void __noreturn uk_steal_hog_fn(void *argp)
{
	struct uk_steal_hog *h = argp;

	h->t0 = ukplat_monotonic_clock();
	uk_store_n(&h->started, 1);
	while (ukplat_monotonic_clock() - h->t0 < UK_STEAL_T_HOG_NS)
		continue; /* clock read is the loop body: never yields */
	h->done = 1;
	uk_thread_exit();
}

/* One steal probe: arms (first run), then blocks on the home CPU with
 * a deadline that expires while the hog owns that CPU - the deadline
 * expiry nobody on the home CPU can service, the exact population the
 * steal machinery's sleep-queue branch exists for. Which CPU the probe
 * resumes on answers the only question the cases ask: home means the
 * expiry was serviced late by the home CPU itself (not stolen), a
 * foreign CPU means the steal machinery took it.
 */
#ifndef UK_STEAL_T_PARK_NS
#define UK_STEAL_T_PARK_NS (100000000LL) /* 100 ms park */
#endif

struct uk_steal_probe {
	volatile int armed;
	volatile int run_cpu;
	volatile int done;
};

static void __noreturn uk_steal_probe_fn(void *argp)
{
	struct uk_steal_probe *p = argp;
	__snsec deadline;

	p->armed = 1;
	/* Park until the deadline: block arms the sleeper, yield lets
	 * the CPU go (block_until alone does not switch - re-check and
	 * re-block until the expiry actually lands).
	 */
	deadline = ukplat_monotonic_clock() + UK_STEAL_T_PARK_NS;
	do {
		uk_thread_block_timeout(uk_thread_current(),
					deadline -
					    (__snsec)ukplat_monotonic_clock());
		uk_sched_yield();
	} while ((__snsec)ukplat_monotonic_clock() < deadline);
	p->run_cpu = uk_sched_current_cpu();
	p->done = 1;
	uk_thread_exit();
}

/*
 * Run one hog/park/steal window on scheduler `s`. When `mark_live`, opt
 * the probe into the stealable victim set exactly the way clone.c does
 * for posix process threads - safe here because the thread has not run
 * yet and `s` is a foreign scheduler, so no scan can observe a
 * half-marked candidate. Returns the CPU the probe resumed on, -1 on a
 * probe timeout, -2 on setup failure.
 */
static int uk_steal_round(struct uk_sched *s, int mark_live)
{
	static struct uk_steal_probe probe; /* per round, reset here */
	static struct uk_steal_hog hog;
	struct uk_thread *pth, *hth;
	__u64 deadline;

	memset(&probe, 0, sizeof(probe));
	memset(&hog, 0, sizeof(hog));
	probe.run_cpu = -1;

	pth = uk_sched_thread_create(s, uk_steal_probe_fn, &probe, "839-probe");
	if (!pth)
		return -2;
	if (mark_live)
		pth->posix_only = UK_THREAD_POSIX_LIVE;

	/* Let the probe reach its block before the hog takes the CPU:
	 * its deadline must be armed on the home sleep queue when the
	 * stall starts, so that expiry finds the CPU stuck.
	 */
	deadline = ukplat_monotonic_clock() + 200000000ULL;
	while (!probe.armed && ukplat_monotonic_clock() < deadline)
		uk_sched_yield();
	if (!probe.armed)
		return -2;

	hth = uk_sched_thread_create(s, uk_steal_hog_fn, &hog, "839-hog");
	if (!hth)
		return -2;

	/* Poll in park slices, yielding each time: the driver must not
	 * starve behind the hog. The probe resumes either stolen
	 * (foreign CPU) or at the hog's end from the home queue.
	 */
	deadline = ukplat_monotonic_clock() + UK_STEAL_T_DEADLINE_NS;
	while (!probe.done && ukplat_monotonic_clock() < deadline) {
		uk_sched_yield();
		uk_thread_block_timeout(uk_thread_current(),
					UK_STEAL_T_SLICE_NS);
	}
	if (!probe.done)
		uk_pr_err("839 round timeout mark=%d hog_done=%d\n", mark_live,
			  hog.done);
	return probe.done ? probe.run_cpu : (hog.done ? -1 : -2);
}

/*
 * Sanity case - a plain created thread runs inside the uktest context
 * on this config (isolates harness issues from steal issues).
 */
static volatile int uk_steal_sanity_ran;

static void __noreturn uk_steal_sanity_fn(void *argp)
{
	(void)argp;
	uk_steal_sanity_ran = uk_sched_current_cpu() + 1;
	uk_thread_exit();
}

UK_TESTCASE(ukschedcoop_steal, test_0_thread_starts)
{
	struct uk_thread *t;
	__u64 deadline;

	t = uk_sched_thread_create(uk_sched_current(), uk_steal_sanity_fn, NULL,
				   "839-sanity");
	UK_TEST_EXPECT_NOT_NULL(t);
	if (!t)
		return;
	deadline = ukplat_monotonic_clock() + 500000000ULL;
	while (!uk_steal_sanity_ran && ukplat_monotonic_clock() < deadline) {
		uk_sched_yield();
		uk_thread_block_timeout(uk_thread_current(), 10000000ULL);
	}
	UK_TEST_EXPECT(uk_steal_sanity_ran);
}

/*
 * Case 1 - kernel infrastructure threads must never be stolen.
 *
 * Red on the unfixed tip: the inverted victim filter (f3be2552) made
 * kernel threads the only stealable population, so the woken probe is
 * taken off the stalled home CPU and resumes on a foreign one. Green on
 * the fix: the probe waits for the hog and resumes at home.
 */
UK_TESTCASE(ukschedcoop_steal, test_1_kernel_threads_never_stolen)
{
	struct uk_sched *home = uk_sched_current();
	int round, cpu;

	if (!uk_steal_other_sched(home)) {
		uk_pr_err("ukschedcoop_steal: single scheduler, skipping\n");
		return;
	}

	for (round = 0; round < UK_STEAL_ROUNDS; round++) {
		cpu = uk_steal_round(home, 0);
		UK_TEST_EXPECT_SNUM_NQ(cpu, -2);
		UK_TEST_EXPECT_SNUM_EQ(cpu, home->cpu_id);
	}
}

/*
 * Case 2 - posix-LIVE opt-in threads must still be stolen.
 *
 * The mechanism exists to rescue threads stuck behind a non-yielding
 * hog on a CPU that cannot service its own queues: that rescue must
 * stay default-ON. Red on the unfixed tip: LIVE threads are exactly the
 * population the inverted filter refused to move, so the probe starves
 * behind the hog and resumes at home. Green on the fix: the probe is
 * taken off the stalled CPU and resumes on a foreign one.
 */
UK_TESTCASE(ukschedcoop_steal, test_2_live_threads_are_stolen)
{
	struct uk_sched *home = uk_sched_current();
	int round, cpu;

	if (!uk_steal_other_sched(home)) {
		uk_pr_err("ukschedcoop_steal: single scheduler, skipping\n");
		return;
	}

	for (round = 0; round < UK_STEAL_ROUNDS; round++) {
		cpu = uk_steal_round(home, 1);
		uk_pr_info("ukschedcoop_steal: LIVE probe resumed on cpu %d "
			   "(home %d)\n",
			   cpu, home->cpu_id);
		UK_TEST_EXPECT_SNUM_NQ(cpu, -2);
		UK_TEST_EXPECT_SNUM_GE(cpu, 0);
		UK_TEST_EXPECT_SNUM_NQ(cpu, home->cpu_id);
	}
}

/*
 * Case 3 - steal vs forced affinity relinks, 10 s churn.
 *
 * LIVE victims are re-pinned by themselves and by a foreign-CPU churner
 * while the steal machinery actively takes them off stalled CPUs: the
 * same thread population and relink-interleaving class as the hardware
 * failure, with the MSI-X wake storm replaced by affinity relinks and
 * timer wakes (same locks, same queue states). A victim that loses a
 * wake or a queue link stops advancing its counter; FAILFAST turns any
 * kernel assert (e.g. the steal-window queued-state assert) into a
 * crash. Green = every victim advances throughout.
 */

struct uk_steal_victim {
	struct uk_thread *th;
	volatile __u64 rounds;
	volatile int stop;
	int home;
	int alt;
};

static void __noreturn uk_steal_victim_fn(void *argp)
{
	struct uk_steal_victim *v = argp;
	struct uk_thread *self = uk_thread_current();
	struct uk_cpumask m;
	int flip = 0;

	while (!v->stop) {
		/* Self re-pin between {home} and {home, alt}: widening
		 * and narrowing the mask under a foreign churner drives
		 * the deferral and re-home relink machinery concurrently
		 * with the steal. (The unpaced variant that excludes
		 * the current CPU is case 4 below: it drives the same
		 * queue-ownership machinery as the ticket 51cd10e3a2
		 * crash report and advances clean on tip and on the
		 * fixed kernel - kept as a rate-bound regression
		 * gate, not as a reproducer.)
		 */
#if UK_STEAL_CHURN_REPIN
		uk_cpumask_zero(&m);
		uk_cpumask_set_cpu((unsigned int)v->home, &m);
		if (flip)
			uk_cpumask_set_cpu((unsigned int)v->alt, &m);
		uk_sched_thread_setaffinity(self, &m);
		flip = !flip;
#endif
		/* Timer wake: block, expire, land on a run queue - every
		 * state a steal window can be opened onto.
		 */
		uk_thread_block_timeout(self, 200000LL); /* 200 us */
		uk_sched_yield();
		uk_fetch_add(&v->rounds, 1);
	}
	uk_thread_exit();
}

struct uk_steal_churner {
	struct uk_steal_victim *v;
	int n;
	volatile int stop;
};

/* Foreign-CPU relinks: alternately shrink and widen each victim's mask.
 * Every call races the steal ownership window on purpose.
 */
static void __noreturn uk_steal_churner_fn(void *argp)
{
	struct uk_steal_churner *ch = argp;
	struct uk_cpumask m;
	__snsec wake;
	int i, wide = 0;

	while (!ch->stop) {
		for (i = 0; i < ch->n; i++) {
			uk_cpumask_zero(&m);
			uk_cpumask_set_cpu((unsigned int)ch->v[i].home, &m);
			if (wide)
				uk_cpumask_set_cpu((unsigned int)ch->v[i].alt,
						   &m);
			uk_sched_thread_setaffinity(ch->v[i].th, &m);
		}
		wide = !wide;
		wake = ukplat_monotonic_clock() + 1000000ULL;
		do {
			uk_thread_block_timeout(
			    uk_thread_current(),
			    wake - (__snsec)ukplat_monotonic_clock());
			uk_sched_yield();
		} while ((__snsec)ukplat_monotonic_clock() < wake);
	}
	uk_thread_exit();
}

UK_TESTCASE(ukschedcoop_steal, test_3_steal_vs_affinity_churn)
{
	static struct uk_steal_victim victims[UK_STEAL_CHURN_VICTIMS];
	static struct uk_steal_churner churner;
	struct uk_sched *home = uk_sched_current();
	struct uk_sched *other;
	__u64 last[UK_STEAL_CHURN_VICTIMS];
	__u64 start, deadline;
	__snsec wake;
	struct uk_thread *chth;
	int i, progressed;

	other = uk_steal_other_sched(home);
	if (!other) {
		uk_pr_err("ukschedcoop_steal: single scheduler, skipping\n");
		return;
	}

	memset(victims, 0, sizeof(victims));
	memset(&churner, 0, sizeof(churner));

	for (i = 0; i < UK_STEAL_CHURN_VICTIMS; i++) {
		victims[i].home = home->cpu_id;
		victims[i].alt = other->cpu_id;
		victims[i].th = uk_sched_thread_create(
		    home, uk_steal_victim_fn, &victims[i], "839-victim");
		UK_TEST_EXPECT_NOT_NULL(victims[i].th);
		if (victims[i].th)
			victims[i].th->posix_only = UK_THREAD_POSIX_LIVE;
	}
	churner.v = victims;
	churner.n = UK_STEAL_CHURN_VICTIMS;
	chth = uk_sched_thread_create(other, uk_steal_churner_fn, &churner,
				      "839-churner");
	UK_TEST_EXPECT_NOT_NULL(chth);

	for (i = 0; i < UK_STEAL_CHURN_VICTIMS; i++)
		last[i] = 0;

	start = ukplat_monotonic_clock();
	deadline = start + UK_STEAL_CHURN_NS;
	do {
		/* Real 1 s park: re-block until the window elapsed. */
		wake = ukplat_monotonic_clock() + 1000000000ULL;
		do {
			uk_thread_block_timeout(
			    uk_thread_current(),
			    wake - (__snsec)ukplat_monotonic_clock());
			uk_sched_yield();
		} while ((__snsec)ukplat_monotonic_clock() < wake);
		progressed = 1;
		for (i = 0; i < UK_STEAL_CHURN_VICTIMS; i++) {
			if (victims[i].rounds <= last[i]) {
				uk_pr_err(
				    "ukschedcoop_steal: victim %d lost in the "
				    "steal/relink churn (rounds %llu)\n",
				    i, (unsigned long long)victims[i].rounds);
				progressed = 0;
				break;
			}
			last[i] = victims[i].rounds;
		}
		UK_TEST_EXPECT(progressed);
	} while (progressed && ukplat_monotonic_clock() < deadline);

	churner.stop = 1;
	for (i = 0; i < UK_STEAL_CHURN_VICTIMS; i++)
		victims[i].stop = 1;
	uk_pr_err("ukschedcoop_steal: churn done rounds=%llu,%llu,%llu\n",
		  (unsigned long long)victims[0].rounds,
		  (unsigned long long)victims[1].rounds,
		  (unsigned long long)victims[2].rounds);
	/* Let the deferrals settle, then leave. */
	uk_thread_block_timeout(uk_thread_current(), 500000000ULL);
}

/*
 * Case 4 - unpaced self-repin hammer [Ticket 51cd10e3a2].
 *
 * The shape case 3's victim loop deliberately avoids: a thread
 * self-repins to a single-CPU mask naming the OTHER CPU and then
 * reaches a schedule point, with no pacing. Every pick then finds the
 * running thread disallowed on this CPU, so the hand-off and moves
 * machinery runs once per iteration - the ~270k setaffinity/s class
 * that tripped the schedcoop `runq_requeue` queued assert (a thread
 * restored onto its source queue under RUN ownership was requeued a
 * second time by the moves loop, and the hand-off fallback accepted a
 * `prev` whose queue link was owned elsewhere). A third thread
 * foreign-repins the hammers back to the full mask at the same unpaced
 * rate - what pthread_setaffinity_np does to a running worker in the
 * 089790be9e stress that produced the crash report - so self-moves
 * and foreign relinks race on the same threads. Measured: the hammer
 * advances clean on the tip too (2x3M rounds smp4, 2x29M smp8) - the
 * 2026-12-05 crash predates the current relink lineage and is not
 * reproducible there; the ownership fix closes the two verified
 * queue-state hazards by construction and this case keeps the shape
 * green: every hammer must advance throughout and stop on demand;
 * FAILFAST turns any kernel assert into a crash.
 */
struct uk_steal_hammer {
	volatile __u64 rounds;
	volatile int stop;
	int cpus[2];
};

static void __noreturn uk_steal_hammer_fn(void *argp)
{
	struct uk_steal_hammer *h = argp;
	struct uk_thread *self = uk_thread_current();
	struct uk_cpumask m;
	int flip = 0;

	while (!h->stop) {
		/* Unpaced: exclude the running CPU, then hit a pick. */
		uk_cpumask_zero(&m);
		uk_cpumask_set_cpu((unsigned int)h->cpus[flip], &m);
		uk_sched_thread_setaffinity(self, &m);
		flip = !flip;
		uk_sched_yield();
		uk_fetch_add(&h->rounds, 1);
	}
	uk_thread_exit();
}

/*
 * Foreign half of the 089790be9e storm shape: repin the hammers to
 * the full mask from another thread, unpaced. Self-moves and foreign
 * relinks then race on the same threads at full rate, like the
 * pthread_setaffinity_np storm against running workers.
 */
struct uk_steal_repin {
	struct uk_thread *tgts[2];
	volatile int stop;
};

static void __noreturn uk_steal_repin_fn(void *argp)
{
	struct uk_steal_repin *r = argp;
	struct uk_cpumask all;
	unsigned int c;

	uk_cpumask_zero(&all);
	for (c = 0; c < UK_CPUMASK_BITS; c++)
		uk_cpumask_set_cpu(c, &all);
	while (!r->stop) {
		uk_sched_thread_setaffinity(r->tgts[0], &all);
		uk_sched_thread_setaffinity(r->tgts[1], &all);
		uk_sched_yield();
	}
	uk_thread_exit();
}

UK_TESTCASE(ukschedcoop_steal, test_4_unpaced_self_repin)
{
	static struct uk_steal_hammer hammers[2];
	static struct uk_steal_repin repin;
	struct uk_sched *home = uk_sched_current();
	struct uk_sched *other;
	__u64 last[2] = {0, 0};
	__u64 start, deadline;
	__snsec wake;
	int i, progressed;

	other = uk_steal_other_sched(home);
	if (!other) {
		uk_pr_err("ukschedcoop_steal: single scheduler, skipping\n");
		return;
	}

	memset(hammers, 0, sizeof(hammers));
	for (i = 0; i < 2; i++) {
		hammers[i].cpus[0] = home->cpu_id;
		hammers[i].cpus[1] = other->cpu_id;
		repin.tgts[i] =
		    uk_sched_thread_create(i ? other : home, uk_steal_hammer_fn,
					   &hammers[i], "51cd-hammer");
		UK_TEST_EXPECT_NOT_NULL(repin.tgts[i]);
	}
	UK_TEST_EXPECT_NOT_NULL(uk_sched_thread_create(home, uk_steal_repin_fn,
						       &repin, "51cd-repin"));

	start = ukplat_monotonic_clock();
	deadline = start + UK_STEAL_HAMMER_NS;
	do {
		/* Real 1 s park: re-block until the window elapsed. */
		wake = ukplat_monotonic_clock() + 1000000000ULL;
		do {
			uk_thread_block_timeout(
			    uk_thread_current(),
			    wake - (__snsec)ukplat_monotonic_clock());
			uk_sched_yield();
		} while ((__snsec)ukplat_monotonic_clock() < wake);
		progressed = 1;
		for (i = 0; i < 2; i++) {
			if (hammers[i].rounds <= last[i]) {
				uk_pr_err(
				    "ukschedcoop_steal: hammer %d lost in the "
				    "unpaced repin storm (rounds %llu)\n",
				    i, (unsigned long long)hammers[i].rounds);
				progressed = 0;
				break;
			}
			last[i] = hammers[i].rounds;
		}
		UK_TEST_EXPECT(progressed);
	} while (progressed && ukplat_monotonic_clock() < deadline);

	repin.stop = 1;
	for (i = 0; i < 2; i++)
		hammers[i].stop = 1;
	uk_pr_err("ukschedcoop_steal: hammer done rounds=%llu,%llu\n",
		  (unsigned long long)hammers[0].rounds,
		  (unsigned long long)hammers[1].rounds);
	/* Let the deferrals settle, then leave. */
	uk_thread_block_timeout(uk_thread_current(), 500000000ULL);
}

uk_testsuite_register(ukschedcoop_steal, NULL);