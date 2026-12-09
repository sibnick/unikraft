/* SPDX-License-Identifier: BSD-3-Clause */
/* Deterministic cross-instance lockstat test, ticket afeafc9837. */
#include <uk/arch/spinlock.h>
#include <uk/atomic.h>
#include <uk/lcpu.h>
#include <uk/lockstat.h>
#include <uk/print.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/thread.h>

#define NCPU 4
#define ITERATIONS 50000
#define TEST_ID UK_LS_MPI_MBOX /* This application creates no mailboxes. */

static __spinlock locks[NCPU];
static unsigned int stage, ready, go, done, attempted, phase2_done, errors;

static void wait_for(unsigned int *v, unsigned int target)
{
	while (__atomic_load_n(v, __ATOMIC_ACQUIRE) < target)
		__asm__ __volatile__("pause");
}

static void first_phase(unsigned int cpu)
{
	unsigned long flags = uk_lcpu_save_irqf();
	unsigned int i;

	ukarch_spin_lock(&locks[cpu]);
	__atomic_fetch_add(&ready, 1, __ATOMIC_RELEASE);
	wait_for(&go, 1);
	for (i = 0; i < ITERATIONS; i++)
		uk_lockstat_add(TEST_ID, 7, i & 1);
	ukarch_spin_unlock(&locks[cpu]);
	uk_lcpu_restore_irqf(flags);
	__atomic_fetch_add(&done, 1, __ATOMIC_RELEASE);
}

static __noreturn void worker(void *arg)
{
	unsigned int cpu = (unsigned int)(unsigned long)arg;

	if ((unsigned int)uk_sched_current_cpu() != cpu)
		__atomic_fetch_add(&errors, 1, __ATOMIC_RELAXED);
	wait_for(&stage, 1);
	first_phase(cpu);
	if (cpu < 3) {
		unsigned long flags;
		__u64 t0;
		int failed;

		wait_for(&stage, 2);
		flags = uk_lcpu_save_irqf();
		t0 = uk_lockstat_tsc();
		failed = !ukarch_spin_trylock(&locks[cpu - 1]);
		if (!failed)
			__atomic_fetch_add(&errors, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&attempted, 1, __ATOMIC_RELEASE);
		uk_lockstat_spin_finish(&locks[cpu - 1], TEST_ID, t0, failed);
		ukarch_spin_unlock(&locks[cpu - 1]);
		uk_lcpu_restore_irqf(flags);
		__atomic_fetch_add(&phase2_done, 1, __ATOMIC_RELEASE);
	}
	uk_thread_exit();
}

static struct uk_sched *scheduler(unsigned int cpu)
{
	struct uk_sched *s;

	for (s = uk_sched_head; s; s = s->next)
		if ((unsigned int)s->cpu_id == cpu)
			return s;
	return NULL;
}

int main(void)
{
	struct uk_lockstat_snapshot before, after, final;
	unsigned long flags;
	unsigned int i;
	int ok;

	/* TSC clamp unit check [Ticket e3952f3330]: a negative delta,
	 * as a skewed or unserialized RDTSC read across a yield gives,
	 * must clamp to zero; zero and positive deltas are exact.
	 */
	ok = uk_lockstat_delta(1000, 999) == 0 &&
	     uk_lockstat_delta((__u64)-1, 0) == 0 &&
	     uk_lockstat_delta(1000, 1000) == 0 &&
	     uk_lockstat_delta(1000, 1234) == 234;
	uk_pr_info("lockstat-test: clamp=%s\n", ok ? "PASS" : "FAIL");

	for (i = 0; i < NCPU; i++)
		ukarch_spin_init(&locks[i]);
	if (uk_sched_current_cpu() != 0 || uk_lockstat_read(TEST_ID, &before))
		return 1;
	for (i = 1; i < NCPU; i++) {
		struct uk_sched *s = scheduler(i);

		if (!s || !uk_sched_thread_create_fn1(
			      s, worker, (void *)(unsigned long)i, 0, 0, false,
			      false, "lockstat-test", NULL, NULL)) {
			uk_pr_crit("lockstat-test: FAIL create cpu %u\n", i);
			return 1;
		}
	}
	__atomic_store_n(&stage, 1, __ATOMIC_RELEASE);
	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&locks[0]);
	__atomic_fetch_add(&ready, 1, __ATOMIC_RELEASE);
	wait_for(&ready, NCPU); /* All four distinct locks are held. */
	__atomic_store_n(&go, 1, __ATOMIC_RELEASE);
	for (i = 0; i < ITERATIONS; i++)
		uk_lockstat_add(TEST_ID, 7, i & 1);
	ukarch_spin_unlock(&locks[0]);
	uk_lcpu_restore_irqf(flags);
	__atomic_fetch_add(&done, 1, __ATOMIC_RELEASE);
	wait_for(&done, NCPU);
	uk_lockstat_read(TEST_ID, &after);
	ok = ok && after.acq - before.acq == NCPU * ITERATIONS &&
	     after.failed - before.failed == NCPU * ITERATIONS / 2 &&
	     after.cycles - before.cycles == NCPU * ITERATIONS * 7;
	uk_pr_info(
	    "lockstat-test: concurrent acq=%lu failed=%lu cycles=%lu %s\n",
	    (unsigned long)(after.acq - before.acq),
	    (unsigned long)(after.failed - before.failed),
	    (unsigned long)(after.cycles - before.cycles),
	    ok ? "PASS" : "FAIL");

	flags = uk_lcpu_save_irqf();
	uk_lockstat_spin_lock(&locks[2], TEST_ID); /* Uncontended. */
	ukarch_spin_unlock(&locks[2]);
	ukarch_spin_lock(&locks[0]);
	ukarch_spin_lock(&locks[1]);
	__atomic_store_n(&stage, 2, __ATOMIC_RELEASE);
	wait_for(&attempted, 2); /* Both failed before either is released. */
	ukarch_spin_unlock(&locks[0]);
	ukarch_spin_unlock(&locks[1]);
	uk_lcpu_restore_irqf(flags);
	wait_for(&phase2_done, 2);
	uk_lockstat_read(TEST_ID, &final);
	ok = ok && final.acq - after.acq == 3 &&
	     final.failed - after.failed == 2 &&
	     __atomic_load_n(&errors, __ATOMIC_RELAXED) == 0;
	uk_pr_info("lockstat-test: probes acq=%lu failed=%lu errors=%u\n",
		   (unsigned long)(final.acq - after.acq),
		   (unsigned long)(final.failed - after.failed), errors);
	uk_pr_info("lockstat-test: VERDICT=%s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
