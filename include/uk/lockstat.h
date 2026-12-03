/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uklockstat: opt-in SMP lock-contention counters.
 *
 * When CONFIG_LIBUKLOCKSTAT is off this header expands to nothing, so
 * every instrumented lock site compiles to the exact same code as the
 * unmodified baseline: zero overhead when the knob is off. When on,
 * each instrumented lock records acquisitions, contended acquisitions,
 * and the blocked wait time (in TSC cycles) spent in the acquire path.
 * The accounting runs while the lock is already held, so the counters
 * need no atomics, and the cycle read only brackets the acquisition; it
 * never reorders or re-scopes the lock itself. [Ticket afeafc9837]
 */
#ifndef __UK_LOCKSTAT_H__
#define __UK_LOCKSTAT_H__

#include <uk/config.h>

#if CONFIG_LIBUKLOCKSTAT

#include <uk/arch/types.h>

/*
 * Instrumented lock slots. The order MUST match lockstat_names[] in
 * lib/uklockstat/lockstat.c. [Ticket afeafc9837]
 */
enum uk_lockstat_id {
	UK_LS_ALLOCBBUDDY = 0,   /* ukallocbbuddy b->lock            */
	UK_LS_FALLOCBUDDY,       /* ukfallocbuddy bfa->lock          */
	UK_LS_VMEM_VAS,          /* ukvmem per-VAS vma-tree (outer)  */
	UK_LS_PAGING,            /* ukpaging paging_lock             */
	UK_LS_SCHED_QLOCK,       /* schedcoop per-CPU qlock          */
	UK_LS_SCHED_MIGRATION,   /* uksched affinity migration lock  */
	UK_LS_MPI_MBOX,          /* ukmpi mailbox ring lock          */
	UK_LS_COUNT
};

/*
 * Wait cycles above this bound classify an acquisition as contended.
 * An uncontended acquire of these locks is a single test-and-set, well
 * under a hundred cycles; a contended one spins for many thousands. The
 * try-lock sites that already observe their own spin pass an explicit
 * flag instead of relying on this threshold. [Ticket afeafc9837]
 */
#define UK_LS_CONTENTION_CYCLES 300

/*
 * Read the timestamp counter. rdtsc under IRQ-off is fine on x86. On a
 * non-x86 build it returns 0 so the acq / contended-by-spin counts
 * still work; the Gate G0 matrix is x86_64 only. [Ticket afeafc9837]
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
 * Explicit record: the caller knows the wait cycles and whether the
 * acquire had to spin. [Ticket afeafc9837]
 */
void uk_lockstat_add(int id, __u64 wait_cycles, int contended);

/*
 * Convenience for opaque ukarch_spin_lock sites: time t0 to now and
 * classify contended purely by the cycle threshold. [Ticket
 * afeafc9837]
 */
static inline void uk_lockstat_record_spin(int id, __u64 t0)
{
	__u64 wait = uk_lockstat_tsc() - t0;

	uk_lockstat_add(id, wait, wait > UK_LS_CONTENTION_CYCLES);
}

/*
 * Print every slot (acq, contended %, mean wait cycles) via uk_pr_info.
 * [Ticket afeafc9837]
 */
void uk_lockstat_dump(void);

#endif /* CONFIG_LIBUKLOCKSTAT */
#endif /* __UK_LOCKSTAT_H__ */
