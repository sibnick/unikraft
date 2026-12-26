/* SPDX-License-Identifier: MIT */
/*
 * Authors: Grzegorz Milos
 *          Robert Kaiser
 *          Costin Lupu <costin.lupu@cs.pub.ro>
 *
 * Copyright (c) 2005, Intel Research Cambridge
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
/*
 * The scheduler is non-preemptive (cooperative), and schedules according
 * to Round Robin algorithm.
 *
 * SMP queue ownership [Ticket 0b5fc23821]
 * ---------------------------------------
 * An SMP runtime starts one schedcoop per logical CPU. The run queue,
 * the sleep queue and the idle deadline are private state of the owner
 * CPU, but other CPUs legitimately reach them through the scheduler
 * operations: `uk_thread_wake()` on a thread that belongs to a foreign
 * scheduler (posix futex wakes, the pthread exit/join wake, driver
 * wake-ups) ends up in `schedcoop_thread_woken_isr()` on the waker's
 * CPU. Local interrupt masking cannot serialize that pair - the owner
 * CPU keeps picking on its queues with its own interrupts off - so
 * every mutation of the shared queues, local or remote, runs under the
 * per-scheduler `qlock`. The critical region never spans a context
 * switch or a call into the affinity layer (migration lock outside,
 * qlock inside), so the lock is held only for bounded list surgery.
 */
#include <uk/plat/config.h>
#include <uk/lcpu.h>
#include <uk/plat/memory.h>
#include <uk/plat/time.h>
#include <uk/atomic.h>
#include <uk/arch/spinlock.h>
#include <uk/sched_impl.h>
#if CONFIG_LIBUKLOCKSTAT
#include <uk/lockstat.h>
#endif
#if CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif /* CONFIG_LIBUKPAGING */
#if CONFIG_LIBUKXCPU
#include <uk/xcpu.h>
#endif /* CONFIG_LIBUKXCPU */
#include <uk/schedcoop.h>
#include <uk/essentials.h>
#include <string.h>
#include "schedcoop.h"

/* Upper bound for an idle halt in multicore images, so that threads
 * handed over through the affinity inbox are taken in within a short
 * time even when the destination CPU has no other reason to wake up.
 */
#define UK_SCHEDCOOP_IDLE_POLL_NS (10000000LL) /* 10 ms */

/* Wake a halted remote CPU after publishing work onto its run_queue or
 * mbox. Uses a Dekker pair with idle_thread_fn(): the publisher writes
 * run_queue/mbox, issues a full memory barrier, then checks c->halting;
 * idle_thread_fn() publishes c->halting = 1 with a full-fence exchange,
 * then re-checks run_queue/mbox before halting. When the target CPU is
 * busy (c->halting == 0), this is a single load with no RMW and no IPI.
 * When halted, only the first waker consumes c->halting and sends one
 * coalesced uk_lcpu_wakeup() IPI. [Ticket f048a9a730]
 */
static inline void schedcoop_kick_if_halting(struct schedcoop *c)
{
#if CONFIG_HAVE_SMP
	int dst = c->sched.cpu_id;

	if (dst < 0 || dst == uk_sched_current_cpu())
		return;

	uk_arch_mb();
	if (uk_load_n(&c->halting) && uk_exchange_n(&c->halting, 0)) {
		__u64 target = (__u64)dst;
		unsigned int one = 1;

		uk_lcpu_wakeup(&target, &one);
	}
#else
	(void)c;
#endif /* CONFIG_HAVE_SMP */
}

/* CPU-migration inbox (see `uk_sched.thread_inbox`).
 *
 * Producers on other CPUs push a not-queued thread here with a CAS,
 * chaining through the `queue` link the thread owns while it belongs to
 * no queue. The owner CPU takes the whole chain with one exchange and
 * enqueues the threads on its own queues, so the inbox itself is touched
 * by several CPUs but its links are thread-owned; queue insertion of
 * taken threads runs on the owner CPU under `qlock`.
 */
static int schedcoop_thread_inbox(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop *c = uksched2schedcoop(s);
	struct uk_thread *head;

	do {
		head = uk_load_n(&c->mbox);
		t->queue.tqe_next = head;
	} while (!uk_compare_exchange_n(&c->mbox, &head, t));

	schedcoop_kick_if_halting(c);

	return 0;
}

/* Drain the inbox: called from the scheduler's own CPU with interrupts
 * off and `qlock` held, from within the schedule path.
 */
static void schedcoop_inbox_drain(struct schedcoop *c)
{
	struct uk_thread *t, *next;

	t = uk_exchange_n(&c->mbox, NULL);
	while (t) {
		next = t->queue.tqe_next;
		t->queue.tqe_next = NULL;

		if (unlikely(uk_thread_is_exited(t))) {
			t = next;
			continue;
		}
		/* The thread arrives marked as mid-move. It is now off
		 * the inbox chain and belongs to this scheduler: place
		 * it under `qlock` and publish the membership.
		 */
		UK_ASSERT(t->queued == UK_THREAD_QUEUED_MOVE);
		t->queued = UK_THREAD_QUEUED_NONE;
		if (uk_thread_is_runnable(t)) {
			UK_TAILQ_INSERT_TAIL(&c->run_queue, t, queue);
			t->queued = UK_THREAD_QUEUED_RUN;
		} else if (t->wakeup_time > 0) {
			/* Blocked with a deadline that moved here
			 * (possibly consumed by a wake while the thread
			 * was in flight, which is why the deadline is
			 * re-checked): re-arm it on this scheduler's
			 * sleep queue so the timeout keeps being
			 * tracked.
			 */
			UK_TAILQ_INSERT_TAIL(&c->sleep_queue, t, queue);
			t->queued = UK_THREAD_QUEUED_SLEEP;
		}

		t = next;
	}
}

/* Wake transition for a thread sitting on this scheduler's sleep queue.
 * Caller holds `qlock` and runs with interrupts off. Performs the whole
 * state change - runnable, deadline consumed, sleep link dropped, run
 * queue hand-off - so that no other CPU can observe a half-done wake.
 * Returns 1 if the thread was placed on the run queue.
 */
static int schedcoop_wake_locked(struct schedcoop *c, struct uk_thread *t)
{
	UK_ASSERT(t->queued == UK_THREAD_QUEUED_SLEEP);
	UK_TAILQ_REMOVE(&c->sleep_queue, t, queue);
	t->queued = UK_THREAD_QUEUED_NONE;
	t->wakeup_time = 0LL;
	uk_thread_set_runnable(t);
	/* See schedcoop_thread_woken_ops(): the QUEUEABLE marker is the
	 * only hand-off for a thread that owns no link. The executing
	 * thread of this CPU must never be queued from here: it still
	 * runs and may block before the switch, leaving a stale link.
	 * [Ticket 8921c68fee]
	 */
	if (uk_thread_is_queueable(t)) {
		UK_TAILQ_INSERT_TAIL(&c->run_queue, t, queue);
		t->queued = UK_THREAD_QUEUED_RUN;
		uk_thread_clear_queueable(t);
		return 1;
	}
	return 0;
}

/* Re-queue a thread that owns no queue link (affinity deferrals below).
 * Takes `qlock` on its own; must not be called with it held. The thread
 * is queued from now on, so it is no longer queueable: a stale marker
 * would let a later wake insert it a second time.
 */
static void schedcoop_runq_requeue(struct schedcoop *c, struct uk_thread *t)
{
	unsigned long flags;

	flags = uk_lcpu_save_irqf();
#if CONFIG_LIBUKLOCKSTAT
	/* Representative qlock site: the cross-CPU wake requeue. This is
	 * the path a producer on another CPU hits when it feeds cpu0's run
	 * queue, so its contention is the sched wake-contention signal.
	 * [Ticket afeafc9837]
	 */
	uk_lockstat_spin_lock(&c->qlock, UK_LS_SCHED_QLOCK);
#else
	ukarch_spin_lock(&c->qlock);
#endif
	UK_ASSERT(t->queued == UK_THREAD_QUEUED_NONE ||
		  t->queued == UK_THREAD_QUEUED_MOVE);
	UK_TAILQ_INSERT_TAIL(&c->run_queue, t, queue);
	t->queued = UK_THREAD_QUEUED_RUN;
	uk_thread_clear_queueable(t);
	ukarch_spin_unlock(&c->qlock);
	uk_lcpu_restore_irqf(flags);
}

/* Move list for affinity deferrals: threads taken out of the queues
 * under `qlock` but moved through the affinity layer only after the
 * lock is dropped (the migration lock nests outside `qlock`). The
 * `queue` link is thread-owned while it belongs to no queue, so it can
 * chain the list.
 */
UK_TAILQ_HEAD(move_list, struct uk_thread);

/*
 * Work stealing [Ticket 8921c68fee].
 *
 * A cooperative per-CPU scheduler has no preemption and no load
 * balancing: threads created on a CPU stay on that CPU's queues. If
 * one of its threads occupies the CPU without yielding - guest code
 * spinning on an event only the threads queued behind it can produce -
 * that backlog never runs and the whole event chain deadlocks while
 * the other CPUs sit idle. An otherwise-unusable CPU (its own run
 * queue empty when it enters `schedule()`, which includes the AP boot
 * threads spinning in `uk_sched_yield()`) drains one thread from a
 * busier CPU instead: run-queue backlog first, then sleep-queue
 * deadlines that have expired, because expiry is serviced only by the
 * owner CPU's `schedule()` and a hogged CPU never runs one.
 *
 * Locking: the whole steal - candidate dequeue, ownership transfer,
 * destination enqueue - runs under the affinity migration lock, the
 * same lock every cross-CPU wake holds, so no locked relink can relink
 * the candidate onto its source in the window between dequeue and move.
 * Victim `qlock`s are taken strictly below it, matching the
 * migration-lock-outside-`qlock` order the wake path uses; this CPU's
 * own `qlock` is never held here (callers run before their pick's
 * queue-lock section).
 *
 * Ownership marker [Ticket 839d290d]: across that window the victim
 * carries `UK_THREAD_QUEUED_STEAL` - it owns no queue link and the
 * link belongs to the steal - instead of a bare NONE that nothing else
 * can tell apart from a thread a relink is free to re-queue. A relink
 * that arrives without the migration lock (the crash mode hardware
 * proved at ticket cd32a82a39: ENA MSI-X wake timing landing inside
 * the dequeue->move window on a scheduler generation whose guards were
 * not yet complete) sees the marker, consumes the wake deadline, and
 * performs no list operation: the stale relink is harmless by
 * construction, not asserted away.
 */
#define UK_SCHEDCOOP_STEAL_COOLDOWN_NS 200000LL

/* A victim's queue is its own CPU's business while that CPU keeps
 * scheduling; only a switch silence of this length marks it as stuck
 * behind a thread that does not yield. Well above any legitimate
 * quantum (lwIP and driver threads yield on the microsecond scale),
 * far below a user-visible hang.
 */
#define UK_SCHEDCOOP_STEAL_STALL_NS 1000000LL

/* DBG VARIANT C: queue-integrity checks. A node on `run_queue` must
 * read queued==RUN (EXECUTING+RUN is a legal transient: a running
 * thread never unlinks itself on block); a node on `sleep_queue` must
 * read queued==SLEEP; a thread may appear on one list at most. Any
 * violation prints the exact thread/cpu state at fault and stops.
 */
/* Silent queue-invariant forensics. [Ticket 8921c68fee]
 * Serial prints inside qlock proved lethal under load (boot-era
 * conclusions from such prints were retracted), so violations only
 * bump counters and snapshot the first few offenders; a late dump
 * path prints them away from any lock.
 */
static struct uk_thread *schedcoop_steal_take(struct schedcoop *v,
					      unsigned int cpu)
{
	struct uk_thread *t, *tmp, *pick = NULL;
	__snsec now = ukplat_monotonic_clock();
	unsigned long flags;

	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&v->qlock);
	/* Runnable backlog: take the tail, the longest-waiting entry.
	 * The secondary-boot threads (name "init") spin in a yield loop
	 * forever and are never real work: moving one only bounces a
	 * busy loop between CPUs, so they are not steal candidates.
	 */
	UK_TAILQ_FOREACH_SAFE(t, &v->run_queue, queue, tmp)
	{
		if (!uk_thread_is_runnable(t) || uk_thread_is_exited(t) ||
		    uk_thread_is_executing(t) || t->ctx_dirty || !t->started ||
		    /* [Ticket 6cbd4d0fce] A run-queue link is owned
		     * by the run queue only while the thread's link
		     * token says RUN: a MOVE (affinity inbox/hand-off)
		     * or SLEEP token means another structure owns the
		     * `queue` link, and stealing through it relinks
		     * one thread onto two CPUs.
		     */
		    t->queued != UK_THREAD_QUEUED_RUN ||
		    t->migrate_pending ||
		    /* Victim set [Ticket 839d290d, design 48629827]:
		     * only posix process threads that opted in
		     * (`posix_only == UK_THREAD_POSIX_LIVE`, raised by
		     * clone.c once the child's TLS and execution
		     * context exist) may be moved. Kernel threads own
		     * per-CPU datapath state - per-core stack state,
		     * per-core heaps, RX-queue pollers - and moving one
		     * corrupts the state of both cores: the hardware
		     * bisection of ticket cd32a82a39 proved the
		     * kernel-inclusive victim set fatal to the ENA RX
		     * path (sustained-load wedge at tip, boot crash at
		     * #32). f3be2552 inverted this filter to "kernel
		     * threads only" while driving the paging epoch
		     * work; that inversion is the tail-era re-arm the
		     * bisect could not otherwise explain. Restore the
		     * documented design (48629827, thread.h).
		     */
		    t->posix_only != UK_THREAD_POSIX_LIVE ||
		    (t->name && strcmp(t->name, "init") == 0) ||
		    !uk_thread_affinity_allows(t, cpu))
			continue;
		pick = t;
	}
	if (pick) {
		UK_TAILQ_REMOVE(&v->run_queue, pick, queue);
		/* Steal-window ownership: the link belongs to this
		 * steal until `uk_sched_thread_steal_to()` lands the
		 * thread; relinks must reject this state. [Ticket
		 * 839d290d]
		 */
		pick->queued = UK_THREAD_QUEUED_STEAL;
		ukarch_spin_unlock(&v->qlock);
		uk_lcpu_restore_irqf(flags);
		return pick;
	}
	/* Expired sleep deadlines: replicate what the owner CPU's
	 * `schedule()` would do at expiry - dequeue, consume the
	 * deadline, raise runnable. The destination's `thread_add()`
	 * links it on its run queue, so unlike the local expiry path
	 * (which can leave the thread to resume as `prev`) it becomes
	 * pickable without the hogged CPU ever scheduling again.
	 */
	UK_TAILQ_FOREACH_SAFE(t, &v->sleep_queue, queue, tmp)
	{
		if (!t->wakeup_time || t->wakeup_time > now ||
		    uk_thread_is_exited(t) || uk_thread_is_executing(t) ||
		    t->ctx_dirty || !t->started ||
		    /* [Ticket 6cbd4d0fce] Same link-ownership rule as
		     * the run-queue branch, transposed to this queue:
		     * only a SLEEP token means the sleep queue owns
		     * the link. The is_executing check mirrors the
		     * run-queue branch: an executing thread must never
		     * be stolen, whatever queue it is (wrongly) listed
		     * on.
		     */
		    t->queued != UK_THREAD_QUEUED_SLEEP ||
		    t->migrate_pending ||
		    t->posix_only != UK_THREAD_POSIX_LIVE ||
		    !uk_thread_affinity_allows(t, cpu))
			continue;
		pick = t;
	}
	if (pick) {
		UK_TAILQ_REMOVE(&v->sleep_queue, pick, queue);
		/* Steal-window ownership, see the run-queue branch.
		 * [Ticket 839d290d]
		 */
		pick->queued = UK_THREAD_QUEUED_STEAL;
		pick->wakeup_time = 0LL;
		uk_thread_set_runnable(pick);
	}
	ukarch_spin_unlock(&v->qlock);
	uk_lcpu_restore_irqf(flags);

	return pick;
}

/* Steal one thread from another started scheduler onto `c`. Called
 * with this CPU's `qlock` not held; interrupts off by the caller.
 * Returns non-zero if a thread landed on this scheduler.
 */
static int schedcoop_dbg_no_steal = 0;

/* DBG CONTROL for the lock-free pick fast path [Ticket 72a7e6a70c]:
 * set non-zero (debugger or build edit) to force the always-locked path
 * on an otherwise identical binary, for A/B measurement of the fast
 * path's effect.
 */
static volatile int schedcoop_dbg_no_fastpath = 0;

static int schedcoop_try_steal(struct schedcoop *c)
{
	struct uk_sched *s;
	struct schedcoop *v;
	struct uk_thread *t;
	unsigned long mflags;
	__snsec now;
	int cpu, moved = 0, rc;

	cpu = uk_sched_current_cpu();
	if (cpu < 0)
		return 0;
	now = ukplat_monotonic_clock();

	if (schedcoop_dbg_no_steal)
		return 0; /* CONTROL: steal fully off */

	/* Unlocked pre-scan: do not take the global migration lock unless
	 * some foreign scheduler actually looks stalled with queued work.
	 * Without this check, every idle CPU hammers the global migration
	 * lock even when no CPU is stalled, starving cross-CPU wakes at
	 * -smp >= 4. [Ticket f048a9a730]
	 */
	for (s = uk_sched_head; s; s = s->next) {
		if (s == &c->sched || !s->is_started || s->cpu_id < 0)
			continue;
		v = uksched2schedcoop(s);
#if CONFIG_HAVE_SMP
		/* A halted CPU is idle, not stuck behind a non-yielding
		 * thread; its ts_prev_switch simply stopped advancing
		 * while halted. Never steal-thrash on it. [Ticket f048a9a730]
		 */
		if (uk_load_n(&v->halting))
			continue;
#endif /* CONFIG_HAVE_SMP */
		if ((UK_TAILQ_EMPTY(&v->run_queue) &&
		     UK_TAILQ_EMPTY(&v->sleep_queue)) ||
		    now - v->ts_prev_switch < UK_SCHEDCOOP_STEAL_STALL_NS)
			continue;
		goto do_steal;
	}
	return 0;

do_steal:
	mflags = uk_sched_migration_lock_acquire();
	for (s = uk_sched_head; s; s = s->next) {
		if (s == &c->sched || !s->is_started || s->cpu_id < 0)
			continue;
		v = uksched2schedcoop(s);
#if CONFIG_HAVE_SMP
		if (uk_load_n(&v->halting))
			continue;
#endif /* CONFIG_HAVE_SMP */
		/* Unlocked peek: a stale read only costs one pointless
		 * locked attempt or one missed try (retried next tick),
		 * never a corrupted one.
		 */
		if (UK_TAILQ_EMPTY(&v->run_queue) &&
		    UK_TAILQ_EMPTY(&v->sleep_queue))
			continue;
		/* Steal only from a CPU that cannot reach its queues:
		 * one still running `schedule()` at a normal cadence
		 * (its last switch recent) services its own backlog
		 * and deadline expiries, and taking its threads would
		 * be pointless churn. A CPU stuck inside a thread that
		 * does not yield leaves this clock standing still:
		 * that is the starvation this mechanism exists for.
		 */
		if (now - v->ts_prev_switch < UK_SCHEDCOOP_STEAL_STALL_NS)
			continue;
		t = schedcoop_steal_take(v, (unsigned int)cpu);
		if (!t)
			continue;
		/* Failure re-queues the thread on the source (see
		 * `uk_sched_thread_steal_to()`); it cannot get lost.
		 */
		rc = uk_sched_thread_steal_to(t, &c->sched);
		if (rc == 0)
			moved = 1;
		break;
	}
	uk_sched_migration_lock_release(mflags);

	return moved;
}

static void schedcoop_schedule(struct uk_sched *s)
{
	struct schedcoop *c = uksched2schedcoop(s);
	struct uk_thread *prev, *next, *thread, *tmp;
	struct move_list moves = UK_TAILQ_HEAD_INITIALIZER(moves);
	__snsec now, min_wakeup_time;
	unsigned long flags;
	struct uk_thread *handoff = NULL;
	bool idle_pending = false;
	bool prev_requeued = false;
	int cpu;

	/* [Ticket 8921c68fee] Every schedule() - including idle spins -
	 * is a safe point: acknowledge pending TLB invalidations now and
	 * give epoch-deferred frames a chance to be recycled.
	 */
#if CONFIG_LIBUKPAGING
	uk_paging_tlb_self_fence();
#endif /* CONFIG_LIBUKPAGING */

	/* Drain point 1/3 (cross-CPU transport, lib/ukxcpu): a busy
	 * target drains messages here, at worst at the next scheduler
	 * entry. The drain holds no queue lock; uk_xcpu callbacks
	 * bring their own locks (<uk/xcpu.h> contract), so the queue
	 * lock discipline of ticket 0b5fc23821 is untouched.
	 * [Ticket 684061b6f5]
	 */
#if CONFIG_LIBUKXCPU
	if (unlikely(uk_xcpu_work_pending()))
		uk_xcpu_drain_self();
	/* Deferred-wake retry (lib/ukxcpu): cheap when nothing is owed;
	 * picks up coalesced IPIs a previous publish could not raise.
	 * [Ticket 684061b6f5]
	 */
	uk_xcpu_wake_retry();
#endif /* CONFIG_LIBUKXCPU */

	now = ukplat_monotonic_clock();
	prev = uk_thread_current();
	flags = uk_lcpu_save_irqf();

#if 0 // TODO
	if (in_callback)
		UK_CRASH("Must not call %s with a callback\n", __func__);
#endif

	/* Update execution time of current thread */
	/* WARNING: We assume here that scheduler `s` is only responsible for
	 *          the current logical CPU. Otherwise, we would have to store
	 *          the time of the last context switch per logical core.
	 */
	prev->exec_time += now - c->ts_prev_switch;
	c->ts_prev_switch = now;

	/* The scheduler instances with affinity support maintain the
	 * EXECUTING marker: `prev` is the running thread of this CPU.
	 */
	uk_thread_set_executing(prev);

	cpu = uk_sched_current_cpu();

	/* Nothing of ours to run: take over backlog from a CPU that
	 * cannot service it itself (see `schedcoop_try_steal()`). The
	 * run-queue test is an unlocked heuristic for the same reason
	 * as the victim peek there; the steal itself is fully locked.
	 */
	if (UK_TAILQ_EMPTY(&c->run_queue) &&
	    now - c->steal_last_try > 10000000LL) {
		c->steal_last_try = now;
		schedcoop_try_steal(c);
	}

	/* [Ticket 72a7e6a70c] Lock-free nothing-to-do fast path.
	 *
	 * A busy-poll workload is a schedule() loop, and this pick region
	 * ran unconditionally at ~1.5M iterations/s/CPU. Measured with
	 * sharded counters (uklockstat ffaabec7), the qlock here is not
	 * contended - failed/acq = 0.0005% at -smp 4 - so the cost of the
	 * acquire itself is the ticket's residual, and for a lone
	 * runnable thread the region can only conclude `next = prev`.
	 *
	 * The witnesses are read without the lock deliberately, exactly
	 * as the steal path already peeks victim queues: each names a
	 * condition the locked path keys on identically - the two queues,
	 * the migration inbox (`mbox` is an atomic pointer and the locked
	 * path tests it the same way), and prev's pick eligibility, which
	 * is the locked path's own `next = prev` branch for an empty
	 * run queue. When all say "nothing to do", everything after the
	 * pick region (move completion, hand-off, wake-window requeue,
	 * the switch) is driven by state that stays empty/false here.
	 *
	 * Staleness is bounded the same way cooperative scheduling
	 * already bounds it: with no preemption, enqueued work is
	 * discovered only at schedule() calls, so a false-empty witness
	 * delays a concurrent enqueue by at most this iteration - taking
	 * the lock at this call would only have narrowed the same window.
	 * A false-busy witness costs one locked iteration. `prev` is by
	 * construction this CPU's running thread: only this CPU
	 * transitions its RUNNING/blocking state, and cross-CPU wakes of
	 * a running thread are consumed without enqueueing by the
	 * queueable-marker protocol [Ticket 8921c68fee], so prev's
	 * witness fields cannot change under this check.
	 */
	if (!schedcoop_dbg_no_fastpath && !uk_load_n(&c->run_queue.tqh_first) &&
	    !uk_load_n(&c->sleep_queue.tqh_first) && !uk_load_n(&c->mbox) &&
	    uk_thread_is_runnable(prev) && !uk_thread_is_exited(prev) &&
	    uk_load_n(&prev->queued) == UK_THREAD_QUEUED_NONE &&
	    (cpu < 0 || uk_thread_affinity_allows(prev, (unsigned int)cpu))) {
		next = prev;
		goto post_pick;
	}

#if CONFIG_LIBUKLOCKSTAT
	/* Representative qlock site: the per-CPU schedule() pick region.
	 * [Ticket afeafc9837]
	 */
	uk_lockstat_spin_lock(&c->qlock, UK_LS_SCHED_QLOCK);
#else
	ukarch_spin_lock(&c->qlock);
#endif

	/* Examine all sleeping threads.
	 * Wake up expired ones and find the time when the next timeout expires.
	 */
	min_wakeup_time = 0;
	UK_TAILQ_FOREACH_SAFE(thread, &c->sleep_queue, queue, tmp)
	{
		if (likely(thread->wakeup_time)) {
			/* A migrate_pending thread was affinity-moved
			 * while parked here: cut its deadline and
			 * finish the move now instead of waiting.
			 */
			if (thread->wakeup_time <= now ||
			    unlikely(thread->migrate_pending)) {
				int enqueued = schedcoop_wake_locked(c, thread);
				/* Finish an affinity hand-off: the thread
				 * is runnable and queued on this CPU now,
				 * safely off its stack. Take it out of the
				 * queue and move it to the scheduler of an
				 * allowed CPU. Re-homing calls into the
				 * affinity layer, so defer it until after
				 * `qlock` drops: park the thread on the
				 * move list, owning its own link.
				 */
				if (unlikely(thread->migrate_pending)) {
					thread->migrate_pending = 0;
					if (enqueued) {
						UK_TAILQ_REMOVE(&c->run_queue,
								thread, queue);
						thread->queued =
						    UK_THREAD_QUEUED_NONE;
					}
					/* Parked for the move: invisible
					 * to cross-CPU wakes until the
					 * re-home below lands it.
					 */
					thread->queued = UK_THREAD_QUEUED_MOVE;
					uk_thread_set_queueable(thread);
					UK_TAILQ_INSERT_TAIL(&moves, thread,
							     queue);
				}
			} else if (!min_wakeup_time ||
				   thread->wakeup_time < min_wakeup_time)
				min_wakeup_time = thread->wakeup_time;
		}
	}

	/* Take in threads handed over by affinity migrations from other
	 * CPUs before we pick.
	 */
	if (unlikely(uk_load_n(&c->mbox)))
		schedcoop_inbox_drain(c);

	/* Pick the first runnable thread that is allowed to run on this
	 * CPU. Threads whose affinity mask excludes this CPU move to the
	 * scheduler of an allowed CPU (deferred below the lock).
	 */
	next = NULL;
	UK_TAILQ_FOREACH_SAFE(thread, &c->run_queue, queue, tmp)
	{
		if (cpu >= 0 &&
		    !uk_thread_affinity_allows(thread, (unsigned int)cpu)) {
			UK_TAILQ_REMOVE(&c->run_queue, thread, queue);
			/* Invisible to wakes while it waits on the move
			 * list below the lock.
			 */
			thread->queued = UK_THREAD_QUEUED_MOVE;
			uk_thread_set_queueable(thread);
			UK_TAILQ_INSERT_TAIL(&moves, thread, queue);
			continue;
		}
		next = thread;
		UK_TAILQ_REMOVE(&c->run_queue, next, queue);
		next->queued = UK_THREAD_QUEUED_NONE;

		UK_ASSERT(next != prev);
		UK_ASSERT(uk_thread_is_runnable(next));
		UK_ASSERT(!uk_thread_is_exited(next));
		break;
	}

	/* DBG VARIANT D: the thread running schedule() must own the
	 * EXECUTING marker of this CPU. If it does not, it was started
	 * while it was executing (or in the eviction window) elsewhere.
	 */
	if (next) {
		/* Put previous thread on the end of the list, unless its
		 * affinity excludes this CPU. Then it hands off to the
		 * destination CPU instead (deferred below the lock), so
		 * the switch leaves it safely.
		 */
		if ((prev != &c->idle) && uk_thread_is_runnable(prev) &&
		    !uk_thread_is_exited(prev) &&
		    prev->queued == UK_THREAD_QUEUED_NONE) {
			if (cpu < 0 || uk_thread_affinity_allows(
					   prev, (unsigned int)cpu)) {
				UK_TAILQ_INSERT_TAIL(&c->run_queue, prev,
						     queue);
				prev->queued = UK_THREAD_QUEUED_RUN;
			} else
				handoff = prev;
		}
	} else if (uk_thread_is_runnable(prev) && !uk_thread_is_exited(prev) &&
		   prev->queued == UK_THREAD_QUEUED_NONE &&
		   (cpu < 0 ||
		    uk_thread_affinity_allows(prev, (unsigned int)cpu))) {
		next = prev;
	} else if (uk_thread_is_runnable(prev) && !uk_thread_is_exited(prev) &&
		   prev->queued == UK_THREAD_QUEUED_NONE) {
		/* The running thread must leave this CPU and nothing
		 * allowed here is queued. Start the hand-off (deferred
		 * below the lock) and idle: the idle loop re-runs
		 * schedule() immediately (expired deadline), which
		 * completes the move. If the thread has nowhere to go
		 * (no started scheduler on an allowed CPU yet), it stays.
		 *
		 * A `prev` whose queue link is not its own (RUN/MOVE/
		 * STEAL: some other structure already owns it) must not
		 * start a hand-off either; idle and leave it to its
		 * owner. [Ticket 51cd10e3a2]
		 */
		handoff = prev;
		idle_pending = true;
	} else {
		/*
		 * Schedule idle thread that will halt the CPU
		 * We select the idle thread only if we do not have anything
		 * else to execute
		 */
		c->idle_return_time = min_wakeup_time;
		next = &c->idle;
		uk_sched_stats_idle_count_incr(s);
	}

	ukarch_spin_unlock(&c->qlock);

post_pick:
	/* Outside `qlock`, interrupts still off: complete the deferred
	 * affinity moves. The migration lock nests outside `qlock`, so
	 * the affinity layer must be called with the queue lock dropped;
	 * each parked thread owns its queue link while it waits here.
	 * A failed move never loses the thread, but the two failure
	 * shapes differ. A positive return means the affinity layer did
	 * not move the thread at all (it is still parked with its MOVE
	 * marker), so this queue must take it back. A negative return
	 * means `move_thread()` already restored the thread onto its
	 * source queue under `RUN` ownership - requeuing here would
	 * double-insert it and trip the `runq_requeue()` queued
	 * assert. [Ticket 51cd10e3a2]
	 */
	UK_TAILQ_FOREACH_SAFE(thread, &moves, queue, tmp)
	{
		UK_TAILQ_REMOVE(&moves, thread, queue);
		thread->queue.tqe_next = NULL;
		if (uk_sched_thread_rehome_dequeued(thread) > 0)
			schedcoop_runq_requeue(c, thread);
	}

	if (handoff) {
		if (uk_sched_thread_migrate_handoff(handoff) == 0) {
			/* Hand-off started: the thread is parked on this
			 * scheduler's sleep queue. Idle until the next
			 * schedule run, which completes the move
			 * (expired deadline).
			 */
			if (idle_pending) {
				ukarch_spin_lock(&c->qlock);
				c->idle_return_time = 1;
				ukarch_spin_unlock(&c->qlock);
				uk_sched_stats_idle_count_incr(s);
			}
			if (next == NULL)
				next = &c->idle;
		} else if (next == NULL && idle_pending) {
			/* Nowhere to go: keep running it here. */
			next = handoff;
		} else {
			/* A different thread was picked: the previous one
			 * goes back on this run queue until its CPU
			 * appears.
			 */
			schedcoop_runq_requeue(c, handoff);
			prev_requeued = true;
			if (next == NULL)
				next = &c->idle;
		}
	}

	if (next != prev) {
		ukarch_spin_lock(&c->qlock);
		/*
		 * Wake window [Ticket 8921c68fee]: a cross-CPU wake that
		 * lands after the pick above and before this lock finds
		 * `prev` without the QUEUEABLE marker (it was only ever
		 * raised on eviction, below) and without a queue link, so
		 * the woken operation consumes it without enqueueing. The
		 * wake then left `prev` runnable on no queue, and every
		 * later wake short-circuits on the runnable flag: the
		 * thread is orphaned for good. Re-queue such a `prev`
		 * here, still under `qlock`: at this point the pick did
		 * not run `prev`, so its link is free.
		 */
		if (prev != &c->idle && uk_thread_is_runnable(prev) &&
		    !uk_thread_is_exited(prev) &&
		    prev->queued == UK_THREAD_QUEUED_NONE &&
		    (cpu < 0 ||
		     uk_thread_affinity_allows(prev, (unsigned int)cpu))) {
			UK_TAILQ_INSERT_TAIL(&c->run_queue, prev, queue);
			prev->queued = UK_THREAD_QUEUED_RUN;
			uk_thread_clear_queueable(prev);
			prev_requeued = true;
		}
		/*
		 * Queueable is used to cover the case when during a
		 * context switch, the thread that is about to be
		 * evacuated is interrupted and woken up. A thread that
		 * was already re-queued above owns its queue link and
		 * must not carry the marker.
		 */
		if (!prev_requeued)
			uk_thread_set_queueable(prev);
		uk_thread_clear_queueable(next);

		/* Claim the link of `next`: between the pick and this
		 * lock, a cross-CPU wake may have queued the thread
		 * the pick had already taken out of the run queue: it
		 * is runnable, on no queue of its own making, and not
		 * executing yet, so the wake was right to enqueue
		 * it. But `next` is about to run here: a thread that
		 * executes while still linked gets no unlink when it
		 * blocks (the block path never removes the running
		 * thread), so the link would go stale and poison the
		 * queue. Drop it before publishing EXECUTING, which
		 * closes the window again: from here on the executing
		 * marker keeps foreign wakes away. [Ticket 8921c68fee]
		 */
		if (next->queued == UK_THREAD_QUEUED_RUN) {
			UK_TAILQ_REMOVE(&c->run_queue, next, queue);
			next->queued = UK_THREAD_QUEUED_NONE;
		}
		/* `next` becomes the executing thread of this CPU; `prev`
		 * stops executing when the context switch below leaves it.
		 * The affinity code must not move `prev` out of the queue
		 * it is on while it still executes here, so we clear the
		 * marker only now and set it on `next`.
		 */
		uk_thread_clear_executing(prev);
		uk_thread_set_executing(next);
		/* Work-steal hand-off guard: `prev` stops being the
		 * executing thread here, but its registers land in its
		 * context only at the switch below. Until this CPU's
		 * post-switch epilogue clears the marker, foreign CPUs
		 * must not pick `prev`: the queue would publish a
		 * thread whose context is still half-live on this CPU,
		 * and resuming it elsewhere runs it twice. The commit
		 * runs on this CPU immediately after the switch, so a
		 * committed backlog stays fully stealable - only the
		 * switch window itself is closed. [Ticket 8921c68fee]
		 */
		if (prev != &c->idle) {
			prev->ctx_dirty = 1;
			c->last_evicted = prev;
		} else
			c->last_evicted = NULL;
		ukarch_spin_unlock(&c->qlock);
	}

	uk_sched_stats_sched_count_incr(s);

	/* Variant F: interrupts stay masked until the switch has
	 * completed. `uk_sched_thread_switch()` flips this CPU's TLS
	 * pointer and aux-stack slot to `next`'s before loading its
	 * context; an ISR landing inside that window writes through
	 * `next`'s UKTLS and aux chain while `prev`'s registers are
	 * still live - `next`'s per-thread syscall state gets
	 * corrupted by whoever gets serviced. The flags are restored
	 * below the switch: after it, this CPU runs `next`'s context
	 * and the restore lands in its epilogue, exactly as before
	 * for the resuming thread.
	 */
	if (prev != next) {
		if (next != &c->idle)
			uk_sched_stats_next_count_incr(s);
		/* A never-started thread resumes at its entry point,
		 * not in a schedule() epilogue, so no post-switch
		 * statement of ours would ever run for it: unmask
		 * before the jump for that case only (pre-F
		 * behavior). A resuming thread reaches its own
		 * epilogue restore with its own saved flags.
		 */
		if (!next->started)
			uk_lcpu_restore_irqf(flags);
			/* [Ticket 8921c68fee] The next thread may run in an
			 * address space whose mappings other CPUs changed while
			 * this CPU was halted (skipped by IPI shootdown) or
			 * IRQ-masked: drop stale TLB entries before handing the
			 * CPU to user code.
			 */
#if CONFIG_LIBUKPAGING
		uk_paging_tlb_self_fence();
#endif /* CONFIG_LIBUKPAGING */

		uk_sched_thread_switch(next);
		uk_lcpu_restore_irqf(flags);

		/* DBG VARIANT F tripwire: we now run `next`'s context.
		 * The CPU's TLS pointer must be exactly what the
		 * switch loaded from it; anything else means a window
		 * let another owner (or ISR) re-write this CPU's TLS
		 * under us - the exact class that corrupts per-thread
		 * UKTLS state on moved threads.
		 */
		{
			struct uk_thread *me = uk_thread_current();
			__uptr fs = uk_lcpu_tlsp_get();
			/* `me` is the thread the switch loaded: the
			 * CPU's TLS pointer must equal the value the
			 * wrapper took from `me->tlsp`. A mismatch means
			 * this CPU's TLS was rewritten under the switch
			 * (window raced an ISR, or a move re-homed the
			 * thread mid-flight).
			 */
			if (me && me != &c->idle && fs != me->tlsp) {
				uk_pr_crit("QDBG tlsp cpu%d: fs=%p me=%p(%s) "
					   "want=%p fl=0x%x q=%d sched=%p\n",
					   cpu, (void *)fs, me,
					   me->name ? me->name : "?",
					   (void *)me->tlsp, me->flags,
					   (int)me->queued, (void *)me->sched);
				UK_BUG();
			}
		}

		/* Context hand-off commit: running here means the
		 * switch above saved the evicted thread's full
		 * context - it is safe for any CPU to pick it now.
		 * This runs on this CPU immediately after the switch,
		 * so committed backlog remains fully stealable; only
		 * the switch window itself stays closed.
		 */
		if (c->last_evicted) {
			c->last_evicted->ctx_dirty = 0;
			c->last_evicted = NULL;
		}
	} else
		uk_lcpu_restore_irqf(flags);
}

static void schedcoop_yield(struct uk_sched *s)
{
	uk_sched_stats_yield_count_incr(s);
	schedcoop_schedule(s);
}

static int schedcoop_thread_add(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop *c = uksched2schedcoop(s);
	unsigned long flags;

	UK_ASSERT(t);
	UK_ASSERT(!uk_thread_is_exited(t));

	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&c->qlock);
	/* Add to run queue if runnable. Threads in flight through an
	 * inbox (`queued == MOVE`) were detached by their mover; the
	 * affinity layer normalizes them before calling in.
	 */
	if (uk_thread_is_runnable(t) && t->queued == UK_THREAD_QUEUED_NONE) {
		UK_TAILQ_INSERT_TAIL(&c->run_queue, t, queue);
		t->queued = UK_THREAD_QUEUED_RUN;
		ukarch_spin_unlock(&c->qlock);
		uk_lcpu_restore_irqf(flags);
		schedcoop_kick_if_halting(c);
		return 0;
	}
	ukarch_spin_unlock(&c->qlock);
	uk_lcpu_restore_irqf(flags);

	return 0;
}

static void schedcoop_thread_remove(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop *c = uksched2schedcoop(s);
	unsigned long flags;

	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&c->qlock);
	/* Detach according to real membership, never by assumption: a
	 * thread may belong to no queue here (for example blocked
	 * without a deadline), and blindly unlinking it corrupts the
	 * list. [Ticket 0b5fc23821]
	 */
	if (t->queued == UK_THREAD_QUEUED_RUN && t != uk_thread_current()) {
		UK_TAILQ_REMOVE(&c->run_queue, t, queue);
		t->queued = UK_THREAD_QUEUED_NONE;
	} else if (t->queued == UK_THREAD_QUEUED_SLEEP) {
		/* Blocked with a deadline: the thread sits on the sleep
		 * queue. Leaving the link behind would corrupt the queue
		 * when the thread moves to another CPU via affinity.
		 */
		UK_TAILQ_REMOVE(&c->sleep_queue, t, queue);
		t->queued = UK_THREAD_QUEUED_NONE;
	}
	ukarch_spin_unlock(&c->qlock);
	uk_lcpu_restore_irqf(flags);
}

static void schedcoop_thread_blocked(struct uk_sched *s, struct uk_thread *t)
{

	struct schedcoop *c = uksched2schedcoop(s);
	unsigned long flags;

	UK_ASSERT(uk_lcpu_irqs_disabled());

	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&c->qlock);
	if (t->queued == UK_THREAD_QUEUED_RUN && t != uk_thread_current()) {
		UK_TAILQ_REMOVE(&c->run_queue, t, queue);
		t->queued = UK_THREAD_QUEUED_NONE;
	}
	if (t->wakeup_time > 0 && t->queued == UK_THREAD_QUEUED_NONE) {
		UK_TAILQ_INSERT_TAIL(&c->sleep_queue, t, queue);
		t->queued = UK_THREAD_QUEUED_SLEEP;
	}
	/* Hand-off guard: `t` may sit on a queue from this instant,
	 * but the CPU that ran it commits its context only at the
	 * switch that follows this call. Foreign pickers stay off
	 * until that switch commits (the epilogue clears the
	 * marker). [Ticket 8921c68fee]
	 */
	t->ctx_dirty = 1;
	ukarch_spin_unlock(&c->qlock);
	uk_lcpu_restore_irqf(flags);
}

/* Shared body of the `thread_woken` operations. Callable from any CPU,
 * including an ISR on a foreign CPU: it takes `qlock` itself. Reached
 * from `uk_thread_wake()` / `uk_thread_wake_isr()` under the global
 * migration lock, so it never interleaves with an affinity move of the
 * target thread. The deadline is consumed here, under `qlock`:
 * `uk_thread_wake()` delegates it to this operation so a late clear can
 * never clobber a timeout the owner CPU just re-armed.
 */
void schedcoop_thread_woken_ops(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop *c = uksched2schedcoop(s);
	unsigned long flags;
	int enqueued = 0;

	/* This is the cross-CPU wake path the queue lock exists for. */
	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&c->qlock);
	if (t->queued == UK_THREAD_QUEUED_MOVE ||
	    t->queued == UK_THREAD_QUEUED_STEAL) {
		/* Mid affinity move (or parked for one), or inside a
		 * work-steal window: the thread belongs to no queue
		 * right now, its link is owned by the mover. Consume
		 * the deadline so the destination re-queues it runnable
		 * when it lands, but touch no list. The STEAL case is
		 * what makes a relink that skipped the migration lock
		 * harmless instead of corrupting queued-state in the
		 * steal's dequeue->move window. [Ticket 839d290d]
		 */
		t->wakeup_time = 0LL;
	} else {
		if (t->queued == UK_THREAD_QUEUED_SLEEP) {
			UK_TAILQ_REMOVE(&c->sleep_queue, t, queue);
			t->queued = UK_THREAD_QUEUED_NONE;
		}
		t->wakeup_time = 0LL;
		/* Queue a runnable thread that owns no queue link.
		 * Two safe cases: the QUEUEABLE marker set by the
		 * owner CPU's eviction switch block (EXECUTING is
		 * cleared right after it, in the same queue-lock
		 * section, so this CPU always sees the pair
		 * consistently), or a foreign thread that provably
		 * does not run on its owner CPU: EXECUTING is held
		 * from pick to eviction, so its absence proves the
		 * thread is off-CPU, and a consumed wake would
		 * orphan it for good. Never queue the executing
		 * thread: it holds no link by design and can still
		 * block before the switch, turning any link into a
		 * stale one. [Ticket 8921c68fee]
		 */
		if (uk_thread_is_runnable(t) &&
		    t->queued == UK_THREAD_QUEUED_NONE &&
		    !uk_thread_is_executing(t) &&
		    (uk_thread_is_queueable(t) || t != uk_thread_current())) {
			UK_TAILQ_INSERT_TAIL(&c->run_queue, t, queue);
			t->queued = UK_THREAD_QUEUED_RUN;
			uk_thread_clear_queueable(t);
			enqueued = 1;
		}
	}
	ukarch_spin_unlock(&c->qlock);
	uk_lcpu_restore_irqf(flags);
	if (enqueued)
		schedcoop_kick_if_halting(c);
}

static __noreturn void idle_thread_fn(void *argp)
{
	struct schedcoop *c = (struct schedcoop *)argp;
	__nsec now, wake_up_time;
	struct uk_thread *first;
	unsigned long flags;

	UK_ASSERT(c);

	for (;;) {
		flags = uk_lcpu_save_irqf();

		/*
		 * FIXME: We assume that `uk_sched_thread_gc()` is non-blocking
		 *        because we implement a cooperative scheduler. However,
		 *        this assumption may not be true depending on the
		 *	  destructor functions that are assigned to the threads
		 *	  and are called by `uk_sched_thread_gc()`.
		 *	  Also check if in the meantime we got a runnable
		 *	  thread.
		 * NOTE:  This idle thread must be non-blocking so that the
		 *        scheduler has always something to schedule.
		 * Lock discipline [Ticket 8921c68fee]: interrupt handlers
		 * wake threads through the global migration lock and then
		 * take this scheduler's queue lock; an interrupt landing
		 * here while the idle thread holds the queue lock would
		 * spin on locks held by the very code it interrupted, and
		 * a second CPU's handler waiting for this queue lock
		 * closes the cycle: a permanent four-CPU lockup. The
		 * loop-head save above already masks interrupts across
		 * every queue-lock section of this loop, matching every
		 * other queue-lock user. [Ticket 7b247c4eac: this scan
		 * used to carry a nested uk_lcpu_save_irqf()/
		 * uk_lcpu_restore_irqf() pair of its own, with a comment
		 * claiming the idle loop reached qlock with interrupts
		 * live - the upstream loop-head mask (fb7c79653) makes
		 * that impossible: the nested save could only ever save
		 * an already-disabled state and its restore was a no-op.
		 * Removed as redundant.]
		 */
		ukarch_spin_lock(&c->qlock);
		first = UK_TAILQ_FIRST(&c->run_queue);
		ukarch_spin_unlock(&c->qlock);

		if (uk_sched_thread_gc(&c->sched) > 0 || first ||
		    uk_load_n(&c->mbox)) {
			/* We collected successfully some garbage or there is
			 * a runnable thread in the queue.
			 * Check if something else can be scheduled now.
			 */
			uk_lcpu_restore_irqf(flags);

			/* Use yield() here instead of schedule(), as the
			 * latter would cause num_sched to exceed num_yield,
			 * which would errneously imply a preemption, as
			 * num_preempt = num_sched - num_yield
			 */
			schedcoop_yield(&c->sched);

			continue;
		}

		/* Read return time set by last schedule operation */
		wake_up_time = (volatile __nsec)c->idle_return_time;
		now = ukplat_monotonic_clock();

		/* Nothing on this CPU's queues: before halting, look
		 * for work a busier CPU cannot run itself. The stolen
		 * thread lands on this run queue, and the next loop
		 * pass sees it and yields to it. `qlock` is not held
		 * here, as the steal's lock order requires.
		 */
		if (!first && uk_load_n(&c->mbox) == 0 &&
		    now - c->steal_last_try >= UK_SCHEDCOOP_STEAL_COOLDOWN_NS) {
			c->steal_last_try = now;
			if (schedcoop_try_steal(c)) {
				/* Same restore discipline as the yield
				 * branch: the flags saved at the loop head
				 * must be unwound before re-entering it, or
				 * the next save records an already-masked
				 * state and interrupts never come back on.
				 */
				uk_lcpu_restore_irqf(flags);
				continue;
			}
		}

		/* In a multicore image this CPU may receive threads
		 * through its affinity inbox at any moment, and the
		 * sender cannot raise an interrupt here (cross-CPU
		 * kicks are not reliable on all platforms). Bound the
		 * halt so the inbox is drained promptly instead of
		 * waiting for an event that may never come.
		 */
		if (uk_sched_head && uk_sched_head->next) {
			__nsec cap = now + UK_SCHEDCOOP_IDLE_POLL_NS;

			if (!wake_up_time || wake_up_time > cap)
				wake_up_time = cap;
		}

		/* Decide on the halt deadline first, and only then
		 * arm the xcpu halt intent: `uk_xcpu_halt_pre()`
		 * counts an entered halt as soon as the pending hint
		 * is clear, so calling it on a pass whose deadline
		 * had already expired counted a halt that was never
		 * taken and armed an intent the same pass then had
		 * to unwind. With the decision first, an expired
		 * pass arms nothing (senders see no stale "halted"
		 * signal) and counts nothing, and its inbound
		 * traffic waits only for the schedule-entry drain of
		 * the `schedcoop_yield()` below - the ordinary
		 * bound for a busy CPU. [Ticket 004dc02ae4]
		 *
		 * Drain point 2/3: on a pass that will halt, the
		 * last scan before halting, plus the Dekker pairing
		 * with `uk_xcpu_send()`: either the sender sees this
		 * CPU's armed halt intent and raises the coalesced
		 * IPI, or this CPU sees the pending hint and drains
		 * instead of halting. If traffic keeps arriving, do
		 * not halt at all: unwind the flags saved at the
		 * loop head and re-enter the idle loop. [Ticket
		 * 684061b6f5]
		 */
		if (!wake_up_time || wake_up_time > now) {
#if CONFIG_LIBUKXCPU
			if (uk_xcpu_halt_pre()) {
				uk_lcpu_restore_irqf(flags);
				continue;
			}
#endif /* CONFIG_LIBUKXCPU */

#if CONFIG_HAVE_SMP
			/* Dekker pairing with schedcoop_kick_if_halting():
			 * publish halt intent with a full-fence exchange, then
			 * re-check run_queue and mbox before halting so no
			 * remote wake can land silently on a halted CPU.
			 * [Ticket f048a9a730]
			 */
			uk_exchange_n(&c->halting, 1);
			if (uk_load_n(&c->run_queue.tqh_first) ||
			    uk_load_n(&c->mbox)) {
				uk_store_n(&c->halting, 0);
#if CONFIG_LIBUKXCPU
				uk_xcpu_halt_post();
#endif /* CONFIG_LIBUKXCPU */
				uk_lcpu_restore_irqf(flags);
				continue;
			}
#endif /* CONFIG_HAVE_SMP */

			/* [Ticket 8921c68fee] A halted CPU cannot use a
			 * stale translation, and gating frame recycling
			 * on its acknowledgment would pin the epoch for
			 * the whole halt: opt out of the gate while
			 * halting (fence first to leave the TLB clean),
			 * opt back in the moment we are back. The wake
			 * path reaches user code only through the
			 * schedule() fences.
			 */
#if CONFIG_LIBUKPAGING
			uk_paging_tlb_self_fence();
			uk_paging_tlb_halted_set(1);
#endif /* CONFIG_LIBUKPAGING */

			if (wake_up_time)
				uk_lcpu_halt_irq_until(wake_up_time);
			else
				uk_lcpu_halt_irq();

#if CONFIG_HAVE_SMP
			uk_store_n(&c->halting, 0);
#endif /* CONFIG_HAVE_SMP */

#if CONFIG_LIBUKPAGING
			uk_paging_tlb_halted_set(0);
#endif /* CONFIG_LIBUKPAGING */

			/* handle pending events if any */
			uk_lcpu_irqs_handle_pending();

			/* Drain point 3/3 companion: clear the halt
			 * intent now that the halt returned and take
			 * in anything published during the wake race
			 * (the IPI that woke us drained from the IPI
			 * handler itself; this catches the messages
			 * that published after that drain).
			 * [Ticket 684061b6f5]
			 */
#if CONFIG_LIBUKXCPU
			uk_xcpu_halt_post();
#endif /* CONFIG_LIBUKXCPU */
		} else {
			/* The deadline expired during this pass: no
			 * halt, and with the intent never armed there
			 * is nothing to unwind. [Ticket 004dc02ae4]
			 */
		}

		uk_lcpu_restore_irqf(flags);

		/* Try to schedule a thread that might now be available.
		 * Use yield() here instead of schedule(), as the
		 * latter would cause num_sched to exceed num_yield,
		 * which would errneously imply a preemption, as
		 * num_preempt = num_sched - num_yield
		 */
		schedcoop_yield(&c->sched);
	}
}

static int schedcoop_start(struct uk_sched *s,
			   struct uk_thread *main_thread __maybe_unused)
{
	struct schedcoop *c = uksched2schedcoop(s);

	UK_ASSERT(main_thread);
	UK_ASSERT(main_thread->sched == s);
	UK_ASSERT(uk_thread_is_runnable(main_thread));
	UK_ASSERT(!uk_thread_is_exited(main_thread));
	UK_ASSERT(uk_thread_current() == main_thread);

	/* Since we are now starting to schedule, we save the current timestamp
	 * as the start time for the first time slice.
	 */
	c->ts_prev_switch = ukplat_monotonic_clock();

	/* NOTE: We do not put `main_thread` into the thread list.
	 *       Current running threads will be added as soon as
	 *       a different thread is scheduled.
	 */

	uk_lcpu_enable_irq();

	return 0;
}

static const struct uk_thread *schedcoop_idle_thread(struct uk_sched *s,
						     unsigned int proc_id)
{
	struct schedcoop *c = uksched2schedcoop(s);

	/* NOTE: We only support one processing LCPU (for now) */
	if (proc_id > 0)
		return NULL;

	return &(c->idle);
}

struct uk_sched *uk_schedcoop_create(struct uk_alloc *a, struct uk_alloc *sa,
				     struct uk_alloc *auxsa,
				     struct uk_alloc *tls_a)
{
	struct schedcoop *c = NULL;
	int rc;

	uk_pr_info("Initializing cooperative scheduler\n");
	c = uk_zalloc(a, sizeof(struct schedcoop));
	if (!c)
		goto err_out;

	ukarch_spin_init(&c->qlock);
	UK_TAILQ_INIT(&c->run_queue);
	UK_TAILQ_INIT(&c->sleep_queue);

	/* Create idle thread */
	rc = uk_thread_init_fn1(&c->idle, idle_thread_fn, (void *)c, sa,
				STACK_SIZE, auxsa, AUXSTACK_SIZE, a, false,
				NULL, "idle", NULL, NULL);
	if (rc < 0)
		goto err_free_c;

	c->idle.sched = &c->sched;

	uk_sched_init(&c->sched, schedcoop_start, schedcoop_yield,
		      schedcoop_thread_add, schedcoop_thread_remove,
		      schedcoop_thread_blocked, schedcoop_thread_woken_ops,
		      schedcoop_thread_woken_isr, schedcoop_idle_thread, a, sa,
		      auxsa, tls_a);
	c->sched.thread_inbox = schedcoop_thread_inbox;

	/* [Ticket 684061b6f5] Every CPU creates exactly one schedcoop,
	 * so this brings the cross-CPU transport up on every CPU: the
	 * first instance registers the coalesced IPI handler, the
	 * rest are cheap no-ops.
	 */
#if CONFIG_LIBUKXCPU
	if (uk_xcpu_init() != 0)
		uk_pr_warn("ukxcpu: transport init failed; "
			   "cross-CPU delivery disabled\n");
#endif /* CONFIG_LIBUKXCPU */

	/* Add idle thread to the scheduler's thread list */
	UK_TAILQ_INSERT_TAIL(&c->sched.thread_list, &c->idle, thread_list);

	return &c->sched;

err_free_c:
	uk_free(a, c);
err_out:
	return NULL;
}
