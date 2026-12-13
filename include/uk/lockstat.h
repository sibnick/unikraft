/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uklockstat: opt-in SMP lock-contention counters.
 *
 * When CONFIG_LIBUKLOCKSTAT is off this header expands to nothing, so
 * every instrumented lock site compiles to the exact same code as the
 * unmodified baseline: zero overhead when the knob is off. When on,
 * each instrumented site records acquisitions, failed initial attempts,
 * and elapsed acquire-path TSC cycles. Counters aggregate lock instances
 * atomically. An initial trylock can perturb timing; its failure is an
 * observed failed attempt, not an uninstrumented contention oracle.
 * [Ticket afeafc9837]
 */
#ifndef __UK_LOCKSTAT_H__
#define __UK_LOCKSTAT_H__

#include <uk/config.h>

#if CONFIG_LIBUKLOCKSTAT

#include <uk/arch/types.h>
#include <uk/arch/spinlock.h>

/*
 * Instrumented lock slots. The order MUST match lockstat_names[] in
 * lib/uklockstat/lockstat.c. [Ticket afeafc9837]
 */
enum uk_lockstat_id {
	UK_LS_ALLOCBBUDDY = 0, /* ukallocbbuddy b->lock            */
	UK_LS_FALLOCBUDDY,     /* ukfallocbuddy bfa->lock          */
	UK_LS_VMEM_VAS,	       /* ukvmem per-VAS vma-tree (outer)  */
	UK_LS_PAGING,	       /* ukpaging paging_lock             */
	UK_LS_SCHED_QLOCK,     /* schedcoop per-CPU qlock          */
	UK_LS_SCHED_MIGRATION, /* uksched affinity migration lock  */
	UK_LS_MPI_MBOX,	       /* ukmpi mailbox ring lock          */
	UK_LS_ALLOCPOOL_XCPU,  /* ukallocpool per-pool xcpu_lock   */
	UK_LS_COUNT
};

/*
 * Approximate acquire-path ticks: RDTSC is not serialized and a VAS
 * waiter can yield and migrate, so these are not exact spin cycles.
 * Non-x86 builds return zero. [Ticket afeafc9837]
 */
static inline __u64 uk_lockstat_tsc(void)
{
#if defined(__x86_64__)
	__u64 lo, hi;

	__asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
	return ((__u64)hi << 32) | lo;
#else
	return 0;
#endif
}

/*
 * Acquire-path delta with an underflow guard. RDTSC is not
 * serialized, and the VAS waiter yields and can migrate, so on a
 * slightly skewed TSC the second read can come back below t0.
 * Unclamped, the subtraction underflows to ~UINT64_MAX and
 * poisons the family cycles total. Clamp such deltas to zero.
 * [Ticket e3952f3330]
 */
static inline __u64 uk_lockstat_delta(__u64 t0, __u64 t1)
{
	return t1 > t0 ? t1 - t0 : 0;
}

/* Record an acquisition and whether an attempt failed. The delta
 * must come from uk_lockstat_delta(), never a raw tsc subtraction.
 */
void uk_lockstat_add(int id, __u64 acquire_cycles, int failed);

/*
 * The enabled build probes with trylock once; after a failed attempt it
 * uses the original blocking primitive. A failed try is observable, but
 * can include an exclusive-store failure on arm64 and is not an exact
 * measurement of the uninstrumented lock's behaviour. The caller must
 * retain the original IRQ discipline and release the lock normally.
 */
static inline void uk_lockstat_spin_finish(__spinlock *lock, int id, __u64 t0,
					   int failed)
{
	if (failed)
		ukarch_spin_lock(lock);
	uk_lockstat_add(id, uk_lockstat_delta(t0, uk_lockstat_tsc()), failed);
}

static inline void uk_lockstat_spin_lock(__spinlock *lock, int id)
{
	__u64 t0 = uk_lockstat_tsc();
	int failed = !ukarch_spin_trylock(lock);

	uk_lockstat_spin_finish(lock, id, t0, failed);
}

struct uk_lockstat_snapshot {
	__u64 acq;
	__u64 failed;
	__u64 cycles;
};

/* Individual fields are atomic; a live snapshot is not transactional.
 *
 * Counters are sharded by CPU (lib/uklockstat/lockstat.c) so that an
 * instrumented acquire touches only its own CPU's cache line; uk_lockstat_read()
 * is the total over the shards and is therefore a sum of values from slightly
 * different instants. uk_lockstat_read_shard() is the per-shard view, which is
 * how a reader tells a hot lock apart from a hot lock family - all four CPUs
 * hammering one lock looks identical to one CPU hammering it in the total.
 * [Ticket 158]
 */
int uk_lockstat_read(int id, struct uk_lockstat_snapshot *out);
int uk_lockstat_read_shard(int id, unsigned int shard,
			   struct uk_lockstat_snapshot *out);
void uk_lockstat_dump(void);

/*
 * Cooperative dump hook for busy-poll guests: ukschedcoop does not
 * preempt a main() that never yields, so the auto-dump thread
 * starves there. Call this from the application poll loop and it
 * fires the same one-shot boot-delayed dump once the deadline is
 * past. No-op when CONFIG_LIBUKLOCKSTAT_DUMP=n. See
 * lib/uklockstat/README.md. [Ticket e3952f3330]
 */
void uk_lockstat_poll(void);

#endif /* CONFIG_LIBUKLOCKSTAT */
#endif /* __UK_LOCKSTAT_H__ */
