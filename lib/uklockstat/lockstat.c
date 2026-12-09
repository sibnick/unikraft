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

#if CONFIG_LIBUKLOCKSTAT

#include <uk/arch.h>
#include <uk/init.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/plat/time.h>
#include <uk/thread.h>
#include <uk/lockstat.h>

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

/* Pad one cache line per family: the plain 3-field struct is 24 B,
 * so unrelated lock families land on shared 64-byte lines and every
 * acquire bounces that line between cores through the LOCK XADDs
 * (false sharing). Padding removes the cross-family bouncing. A
 * per-CPU counter split would also absorb same-family contention
 * but is a redesign (readers and the dump must sum shards) and is
 * deliberately out of scope here. [Ticket e3952f3330]
 */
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
static struct uk_lockstat_counter lockstat_counters[UK_LS_COUNT];

void uk_lockstat_add(int id, __u64 acquire_cycles, int failed)
{
	struct uk_lockstat_counter *ctr;

	if (id < 0 || id >= UK_LS_COUNT)
		return;

	ctr = &lockstat_counters[id];
	__atomic_fetch_add(&ctr->acq, 1, __ATOMIC_RELAXED);
	if (failed)
		__atomic_fetch_add(&ctr->failed, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&ctr->cycles, acquire_cycles, __ATOMIC_RELAXED);
}

int uk_lockstat_read(int id, struct uk_lockstat_snapshot *out)
{
	struct uk_lockstat_counter *ctr;

	if (id < 0 || id >= UK_LS_COUNT || !out)
		return -1;
	ctr = &lockstat_counters[id];
	out->acq = __atomic_load_n(&ctr->acq, __ATOMIC_RELAXED);
	out->failed = __atomic_load_n(&ctr->failed, __ATOMIC_RELAXED);
	out->cycles = __atomic_load_n(&ctr->cycles, __ATOMIC_RELAXED);
	return 0;
}

/* One WARN line per slot; snapshots while writers run are not coherent. */
void uk_lockstat_dump(void)
{
	int i;

	uk_pr_warn("lockstat: ===== SMP lock-contention baseline [Ticket "
		   "afeafc9837] =====\n");
	uk_pr_warn("lockstat: failed=observed failed attempt, cycles=acquire "
		   "path; live snapshot non-transactional\n");
	for (i = 0; i < UK_LS_COUNT; i++) {
		struct uk_lockstat_snapshot s;

		uk_lockstat_read(i, &s);
		uk_pr_warn("lockstat: %-26s acq=%"__PRIu64" failed=%"__PRIu64
			   " cycles=%"__PRIu64"\n",
			   lockstat_names[i], s.acq, s.failed, s.cycles);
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
