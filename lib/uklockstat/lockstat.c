/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uklockstat implementation: per-lock contention counters plus an
 * optional boot-delayed report thread. [Ticket afeafc9837]
 *
 * The counters are only mutated inside the corresponding lock's
 * critical section (already IRQ-off and mutually exclusive per lock),
 * so plain volatile fields are enough; no atomics are needed on the
 * hot path. The dump thread only reads them, best-effort, once at the
 * configured delay. [Ticket afeafc9837]
 */
#include <uk/config.h>
#include <uk/essentials.h>
#include <uk/print.h>
#include <uk/arch/types.h>

#if CONFIG_LIBUKLOCKSTAT

#include <uk/init.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/thread.h>
#include <uk/lockstat.h>

static const char *const lockstat_names[UK_LS_COUNT] = {
	[UK_LS_ALLOCBBUDDY]     = "ukallocbbuddy b->lock",
	[UK_LS_FALLOCBUDDY]     = "ukfallocbuddy bfa->lock",
	[UK_LS_VMEM_VAS]        = "ukvmem vma-tree (per-VAS)",
	[UK_LS_PAGING]          = "ukpaging paging_lock",
	[UK_LS_SCHED_QLOCK]     = "schedcoop qlock",
	[UK_LS_SCHED_MIGRATION] = "uksched migration lock",
	[UK_LS_MPI_MBOX]        = "ukmpi mbox lock",
};

struct uk_lockstat_counter {
	volatile __u64 acq;
	volatile __u64 contended;
	volatile __u64 wait_cycles;
};

static struct uk_lockstat_counter lockstat_counters[UK_LS_COUNT];

void uk_lockstat_add(int id, __u64 wait_cycles, int contended)
{
	struct uk_lockstat_counter *ctr;

	if (id < 0 || id >= UK_LS_COUNT)
		return;

	ctr = &lockstat_counters[id];
	ctr->acq++;
	if (contended)
		ctr->contended++;
	ctr->wait_cycles += wait_cycles;
}

/*
 * One WARN line per slot so the table survives any log-level filter;
 * the runner greps the "lockstat:" tag. cont_pct and mean_wait_cy are
 * integer to keep uk_vsnprintf in its plain-%lu path. [Ticket
 * afeafc9837]
 */
void uk_lockstat_dump(void)
{
	int i;

	uk_pr_warn("lockstat: ===== SMP lock-contention baseline [Ticket afeafc9837] =====\n");
	for (i = 0; i < UK_LS_COUNT; i++) {
		unsigned long acq = (unsigned long)lockstat_counters[i].acq;
		unsigned long cont = (unsigned long)lockstat_counters[i].contended;
		unsigned long wait = (unsigned long)lockstat_counters[i].wait_cycles;

		uk_pr_warn("lockstat: %-26s acq=%lu cont=%lu cont_pct=%lu mean_wait_cy=%lu total_wait_cy=%lu\n",
			   lockstat_names[i], acq, cont,
			   acq ? (cont * 100UL) / acq : 0UL,
			   acq ? wait / acq : 0UL, wait);
	}
	uk_pr_warn("lockstat: ===== end =====\n");
}

#if CONFIG_LIBUKLOCKSTAT_DUMP
/*
 * Wait past the benchmark, print, then park. uk_thread_fn0_t is
 * noreturn, so the thread never returns to its caller. There is no
 * ukplat_poweroff at this base commit, so the run ends when the test
 * runner kills QEMU after the serial log carries the end marker.
 * [Ticket afeafc9837]
 */
static __noreturn void lockstat_dump_thread(void)
{
	uk_pr_info("lockstat: report thread armed, firing in %d s\n",
		   CONFIG_LIBUKLOCKSTAT_DUMP_DELAY_SEC);
	uk_sched_thread_sleep((__nsec)CONFIG_LIBUKLOCKSTAT_DUMP_DELAY_SEC *
			      1000000000LL);
	uk_lockstat_dump();
	for (;;)
		uk_sched_thread_sleep(60000000000LL);
}

static int lockstat_init(struct uk_init_ctx *ictx __unused)
{
	struct uk_sched *s = uk_sched_head;

	if (!s) {
		uk_pr_warn("lockstat: no scheduler yet, dump thread not started\n");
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

#endif /* CONFIG_LIBUKLOCKSTAT */
