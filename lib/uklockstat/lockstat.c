/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uklockstat implementation: per-lock contention counters plus an
 * optional boot-delayed report thread. [Ticket afeafc9837]
 *
 * Distinct lock instances in the same family can be held concurrently,
 * and vmem can also yield or be re-entered. Use lock-free atomics, not
 * another lock, to avoid lost updates and lock-order/IRQ dependencies.
 * Live dumps are not transactional across the three fields.
 * [Ticket afeafc9837]
 */
#include <uk/config.h>
#include <uk/essentials.h>
#include <uk/print.h>
#include <uk/arch/types.h>
#include <stdio.h>

#if CONFIG_LIBUKLOCKSTAT

#include <uk/arch.h>
#include <uk/init.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/plat/time.h>
#include <uk/thread.h>
#include <uk/lockstat.h>
#if CONFIG_HAVE_SMP
#include <uk/pcpuvar.h>
#endif

static const char *const lockstat_names[UK_LS_COUNT] = {
    [UK_LS_ALLOCBBUDDY] = "ukallocbbuddy b->lock",
    [UK_LS_FALLOCBUDDY] = "ukfallocbuddy bfa->lock",
    [UK_LS_VMEM_VAS] = "ukvmem vma-tree (per-VAS)",
    [UK_LS_PAGING] = "ukpaging paging_lock",
    [UK_LS_SCHED_QLOCK] = "schedcoop qlock",
    [UK_LS_SCHED_MIGRATION] = "uksched migration lock",
    [UK_LS_MPI_MBOX] = "ukmpi mbox lock",
    [UK_LS_ALLOCPOOL_XCPU] = "ukallocpool xcpu ingress lock",
};

/* One cache line per (shard, family). The plain 3-field struct is 24 B,
 * so unrelated lock families would land on shared 64-byte lines and every
 * acquire would bounce that line between cores through the LOCK XADDs
 * (false sharing); padding alone removes the cross-family bouncing but not
 * the same-family kind, and that kind is exactly what this library counts.
 * [Ticket e3952f3330]
 *
 * It also mattered for reading the numbers right, not just for cost: on the
 * Track B.0 image at -smp 4, with one line per family, the schedcoop qlock
 * family reported 19.2e9 acquire-path cycles over an 8 s window - about 24%
 * of a 4-CPU budget - on a lock that is per-CPU and whose family showed
 * 3537 failed attempts against 4.0e8 acquisitions (0.0009%). Four cores
 * XADD-ing one line 50M times a second each is the cost that was being
 * measured, not the lock's. So the counters are sharded: an acquire writes
 * the line belonging to its own CPU and never another CPU's, and a reader
 * sums the shards. [Ticket 158]
 *
 * Shards are by CPU id, modulo UK_LOCKSTAT_NSHARDS. Eight is enough to keep
 * the SMP targets (4-8 CPUs) free of cross-CPU sharing, and bounds the cost
 * at NSHARDS * UK_LS_COUNT cache lines (4 KiB) in a build whose whole point
 * is not to change what it measures. All families use the CPU's shard,
 * including families with only one lock instance.
 */
#define UK_LOCKSTAT_NSHARDS 8

struct __align(UK_ARCH_CACHE_LINE_SIZE) uk_lockstat_counter {
	__u64 acq;
	__u64 failed;
	__u64 cycles;
};

/* A libatomic fallback could sleep or take an unknown lock in IRQ context. */
_Static_assert(__atomic_always_lock_free(sizeof(__u64), 0),
	       "uklockstat requires lock-free 64-bit atomics");
_Static_assert(sizeof(struct uk_lockstat_counter) ==
	       UK_ARCH_CACHE_LINE_SIZE,
	       "uklockstat counters must be one cache line each");
static struct uk_lockstat_counter
	lockstat_counters[UK_LOCKSTAT_NSHARDS][UK_LS_COUNT]
	__align(UK_ARCH_CACHE_LINE_SIZE);

/* Which shard this CPU's acquires land in. Reads a per-CPU variable, the
 * same way uk_sched_current_cpu() does, so it is usable from the acquire
 * path itself: IRQ context, and before the scheduler exists.
 */
static inline unsigned int lockstat_shard(void)
{
#if CONFIG_HAVE_SMP
	__u64 idx = uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);

	return (unsigned int)(idx % UK_LOCKSTAT_NSHARDS);
#else /* !CONFIG_HAVE_SMP */
	return 0;
#endif /* CONFIG_HAVE_SMP */
}

void uk_lockstat_add(int id, __u64 acquire_cycles, int failed)
{
	struct uk_lockstat_counter *ctr;

	if (id < 0 || id >= UK_LS_COUNT)
		return;

	ctr = &lockstat_counters[lockstat_shard()][id];
	__atomic_fetch_add(&ctr->acq, 1, __ATOMIC_RELAXED);
	if (failed)
		__atomic_fetch_add(&ctr->failed, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&ctr->cycles, acquire_cycles, __ATOMIC_RELAXED);
}

int uk_lockstat_read_shard(int id, unsigned int shard,
			   struct uk_lockstat_snapshot *out)
{
	const struct uk_lockstat_counter *ctr;

	if (id < 0 || id >= UK_LS_COUNT || shard >= UK_LOCKSTAT_NSHARDS || !out)
		return -1;
	ctr = &lockstat_counters[shard][id];
	out->acq = __atomic_load_n(&ctr->acq, __ATOMIC_RELAXED);
	out->failed = __atomic_load_n(&ctr->failed, __ATOMIC_RELAXED);
	out->cycles = __atomic_load_n(&ctr->cycles, __ATOMIC_RELAXED);
	return 0;
}

/* Total over the shards. Not transactional: a writer can land between two
 * of the loads, so this is a sum of values from slightly different times.
 */
int uk_lockstat_read(int id, struct uk_lockstat_snapshot *out)
{
	struct uk_lockstat_snapshot s;
	unsigned int sh;

	if (id < 0 || id >= UK_LS_COUNT || !out)
		return -1;

	out->acq = out->failed = out->cycles = 0;
	for (sh = 0; sh < UK_LOCKSTAT_NSHARDS; sh++) {
		if (uk_lockstat_read_shard(id, sh, &s))
			return -1;
		out->acq += s.acq;
		out->failed += s.failed;
		out->cycles += s.cycles;
	}
	return 0;
}

/* One WARN line per slot plus a shard breakdown for the families that are
 * actually being taken; snapshots while writers run are not coherent.
 */
void uk_lockstat_dump(void)
{
	/* Counters start at boot, so the monotonic clock is the sampling
	 * window: the cycles column is only interpretable against it (cycles /
	 * window is a rate, cycles / acq is the per-acquire cost).
	 */
	__u64 window_ms = (__u64)(ukplat_monotonic_clock() / 1000000LL);
	int i;

	uk_pr_warn("lockstat: ===== SMP lock-contention baseline [Ticket "
		   "afeafc9837] =====\n");
	uk_pr_warn("lockstat: failed=observed failed attempt, cycles=acquire "
		   "path; live snapshot non-transactional\n");
	uk_pr_warn("lockstat: window=%"__PRIu64
		   " ms, %d counter shards\n",
		   window_ms, UK_LOCKSTAT_NSHARDS);
	for (i = 0; i < UK_LS_COUNT; i++) {
		struct uk_lockstat_snapshot s;
		char line[256];
		unsigned int sh;
		int len;

		uk_lockstat_read(i, &s);
		uk_pr_warn("lockstat: %-26s acq=%"__PRIu64
			   " failed=%"__PRIu64
			   " cycles=%"__PRIu64
			   " cyc/acq=%"__PRIu64
			   "\n",
			   lockstat_names[i], s.acq, s.failed, s.cycles,
			   s.acq ? s.cycles / s.acq : 0);
		if (!s.acq)
			continue;
		len = snprintf(line, sizeof(line),
			       "lockstat:   %-24s acq/shard", "");
		for (sh = 0; sh < UK_LOCKSTAT_NSHARDS; sh++)
			if (uk_lockstat_read_shard(i, sh, &s) == 0)
				len += snprintf(line + len, sizeof(line) - len,
						" %"__PRIu64, s.acq);
		uk_pr_warn("%s\n", line);
	}
	uk_pr_warn("lockstat: ===== end =====\n");
}

#if CONFIG_LIBUKLOCKSTAT_DUMP
/*
 * One-shot arming of the boot-delayed report. Both the dump thread
 * and the poll hook below call lockstat_maybe_dump(); the exchange
 * decides which one prints the table exactly once. [Ticket e3952f3330]
 */
static __u64 lockstat_deadline_nsec;
static int lockstat_fired;

static void lockstat_maybe_dump(void)
{
	if (__atomic_load_n(&lockstat_fired, __ATOMIC_RELAXED))
		return;
	if ((__u64)ukplat_monotonic_clock() < lockstat_deadline_nsec)
		return;
	if (__atomic_exchange_n(&lockstat_fired, 1, __ATOMIC_ACQ_REL))
		return;
	uk_lockstat_dump();
}

/*
 * Wait past the benchmark, print, then park. uk_thread_fn0_t is
 * noreturn, so the thread never returns to its caller. There is no
 * ukplat_poweroff at this base commit, so the run ends when the test
 * runner kills QEMU after the serial log carries the end marker.
 * This thread only fires when the guest yields: a busy-poll main()
 * starves it under schedcoop, so such apps drive uk_lockstat_poll()
 * from their poll loop instead. [Ticket afeafc9837, Ticket e3952f3330]
 */
static __noreturn void lockstat_dump_thread(void)
{
	uk_pr_info("lockstat: report thread armed, firing in %d s\n",
		   CONFIG_LIBUKLOCKSTAT_DUMP_DELAY_SEC);
	uk_sched_thread_sleep((__nsec)CONFIG_LIBUKLOCKSTAT_DUMP_DELAY_SEC *
			      1000000000LL);
	lockstat_maybe_dump();
	for (;;)
		uk_sched_thread_sleep(60000000000LL);
}

static int lockstat_init(struct uk_init_ctx *ictx __unused)
{
	struct uk_sched *s = uk_sched_head;

	lockstat_deadline_nsec =
		(__u64)ukplat_monotonic_clock() +
		(__u64)CONFIG_LIBUKLOCKSTAT_DUMP_DELAY_SEC * 1000000000ULL;
	if (!s) {
		uk_pr_warn(
		    "lockstat: no scheduler yet, dump thread not started\n");
		return 0;
	}
	if (!uk_sched_thread_create_fn0(s, lockstat_dump_thread, 0x0, 0x0,
					false, false, "lockstat-dump", NULL,
					NULL))
		uk_pr_warn("lockstat: dump thread create failed\n");
	return 0;
}
uk_late_initcall(lockstat_init, 0x0);
#endif /* CONFIG_LIBUKLOCKSTAT_DUMP */

/*
 * Cooperative dump hook for busy-poll guests: call this from the
 * application poll loop. Once the boot-relative DUMP_DELAY deadline
 * armed at init is past, it fires the same one-shot dump; it is
 * non-blocking and cheap enough to call every iteration. Under
 * schedcoop a main() that never yields starves the auto-dump
 * thread, so this hook is the supported path to the report there.
 * No-op when CONFIG_LIBUKLOCKSTAT_DUMP=n. [Ticket e3952f3330]
 */
void uk_lockstat_poll(void)
{
#if CONFIG_LIBUKLOCKSTAT_DUMP
	lockstat_maybe_dump();
#endif
}

#endif /* CONFIG_LIBUKLOCKSTAT */
