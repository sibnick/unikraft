/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
#ifndef __UK_SCHEDCOOP_SCHEDCOOP_H__
#define __UK_SCHEDCOOP_SCHEDCOOP_H__

#include <uk/arch/spinlock.h>
#include <uk/schedcoop.h>

struct schedcoop {
	struct uk_sched sched;
	/* Queue ownership. Every mutation of `run_queue`, `sleep_queue`
	 * or `idle_return_time` - from this CPU's schedule path or from a
	 * cross-CPU wake that lands a thread here through the
	 * `thread_woken` operations - holds `qlock`, acquired with
	 * interrupts off on the acting CPU. Local IRQ masking alone does
	 * not serialize a foreign CPU: before this lock existed, a
	 * cross-CPU `uk_thread_wake()` could insert into these queues
	 * while their owner CPU was mid-pick on them, corrupting the
	 * lists and letting one thread be queued on two schedulers at
	 * once, i.e. run on two CPUs at once. [Ticket 0b5fc23821]
	 *
	 * `qlock` is never held across a context switch or across a call
	 * into the affinity layer. Lock order: the affinity migration
	 * lock nests outside `qlock`, never the other way round.
	 */
	struct uk_thread *last_evicted; /* ctx commit pending, see
					 * uk_thread::ctx_dirty */
	__spinlock qlock;
	struct uk_thread_list run_queue;
	struct uk_thread_list sleep_queue;
	/* Lock-free migration inbox (see schedcoop_thread_inbox()):
	 * single-linked through `thread.queue.tqe_next`, pushed with a
	 * CAS by migrating CPUs, drained with one exchange by this
	 * scheduler's CPU. Producers must own no queue link, so the
	 * inbox itself needs no `qlock`; draining runs under it.
	 */
	struct uk_thread *mbox;

	struct uk_thread idle;
	__nsec idle_return_time;
	__nsec ts_prev_switch;
	/* Work-stealing throttle: timestamp of this CPU's last steal
	 * attempt, so an idle CPU pecking at a busy one does not
	 * hammer the migration lock on every yield.
	 */
	__nsec steal_last_try;
#if CONFIG_HAVE_SMP
	/* Halt-intent flag for coalesced cross-CPU wakeup IPIs
	 * (Dekker-paired with run_queue/mbox publication). Set to 1 by
	 * idle_thread_fn() before re-checking run_queue/mbox and
	 * halting; consumed atomically by the first remote waker to
	 * send one uk_lcpu_wakeup() IPI, or cleared after halt returns.
	 * Own cache line so busy CPUs do not bounce this line against
	 * qlock or queue heads. [Ticket f048a9a730]
	 */
	volatile int halting __align(UK_ARCH_CACHE_LINE_SIZE);
#endif /* CONFIG_HAVE_SMP */
};

static inline struct schedcoop *uksched2schedcoop(struct uk_sched *s)
{
	UK_ASSERT(s);

	return __containerof(s, struct schedcoop, sched);
}

void schedcoop_thread_woken_isr(struct uk_sched *s, struct uk_thread *t);
void schedcoop_thread_woken_ops(struct uk_sched *s, struct uk_thread *t);

#endif /* __UK_SCHEDCOOP_SCHEDCOOP_H__ */