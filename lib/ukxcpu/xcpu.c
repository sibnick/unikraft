/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * uk_xcpu: lock-free per-CPU SPSC rings with a coalesced IPI.
 * [Ticket 684061b6f5]
 *
 * MEMORY ORDERING MODEL (x86_64 and ARMv8):
 *   - Ring publication: producer writes the slot, `uk_arch_wmb()`,
 *     then `uk_store_n` to `tail` (SEQ_CST store). The consumer reads
 *     `tail` with `uk_load_n` (SEQ_CST, acquire-equivalent) before
 *     touching the slot, so a visible index always covers the slot
 *     write it publishes. `head` flows back the same way: the
 *     consumer stores it after reading the slot (slot reuse by the
 *     producer is gated by a visible `head`), the producer reads it
 *     to compute free space. Each index is written by exactly one
 *     CPU (tail: producer of the pair, head: consumer of the pair),
 *     read-only for the other side: no CAS, no RMW on the ring.
 *   - Notification: `pending[dst]` is set with `uk_fetch_or` (SEQ_CST
 *     RMW: full fence) after the item is published. The halt intent
 *     `halting[dst]` is published with `uk_exchange_n` (SEQ_CST RMW:
 *     full fence) before the pre-halt CPU reads `pending`. Producer
 *     (publish bit, then read halting) and consumer (publish
 *     halting, then read bit) are therefore a classic Dekker pair
 *     built from two full-fenced RMWs: at least one side observes the
 *     other, so a message can never meet a halted target that will
 *     not be interrupted - either the sender sees the armed halt and
 *     raises the IPI, or the halting CPU sees the bit and drains
 *     before sleeping. The halt itself is not required for delivery:
 *     a busy target drains at the next scheduler entry (bounded
 *     drain point of a cooperative scheduler).
 *   - Overflow: protected by the per-target interrupts-off spinlock,
 *     taken with the established allocator idiom
 *     (`uk_lcpu_save_irqf` around `ukarch_spin_lock`). Spinlocks are
 *     non-recursive; the transport never holds a lock across a
 *     callback.
 */

#include <errno.h>

#include <uk/config.h>
#include <uk/essentials.h>
#include <uk/arch.h>
#include <uk/arch/spinlock.h>
#include <uk/arch/types.h>
#include <uk/atomic.h>
#include <uk/intctlr.h>
#include <uk/lcpu.h>
#include <uk/list.h>
#include <uk/pal/except.h>
#include <uk/pcpuvar.h>
#include <uk/plat/config.h>
#include <uk/print.h>
#include <uk/xcpu.h>

#define UK_XCPU_NCPUS CONFIG_UKPLAT_CPU_MAXCOUNT
#define UK_XCPU_RSIZE CONFIG_LIBUKXCPU_RING_SIZE
#define UK_XCPU_RMASK (UK_XCPU_RSIZE - 1)
/* Bounded scan passes per drain call: under sustained traffic the
 * remainder is picked up by the next drain point instead of pinning
 * a schedule() call to one CPU's inbox. The pre-halt check drains
 * unbounded - there the CPU has nothing else to do.
 */
#define UK_XCPU_DRAIN_PASSES 8

UK_CTASSERT(UK_XCPU_NCPUS >= 2);
UK_CTASSERT(UK_XCPU_NCPUS <= 64);
UK_CTASSERT(UK_XCPU_RSIZE > 0);
UK_CTASSERT((UK_XCPU_RSIZE & UK_XCPU_RMASK) == 0);

/*
 * One SPSC ring per ordered pair. The indices live on separate cache
 * lines (each is written by exactly one side of the pair); the slot
 * array is shared but each entry is written by the producer and read
 * by the consumer exactly once per lap.
 */
struct uk_xcpu_pair {
	/* Consumer-owned: messages taken so far. */
	volatile unsigned int head __align(UK_ARCH_CACHE_LINE_SIZE);
	/* Producer-owned: messages enqueued so far. Monotonic; space
	 * is `UK_XCPU_RSIZE - (tail - head)` with wrap-safe unsigned
	 * arithmetic.
	 */
	volatile unsigned int tail __align(UK_ARCH_CACHE_LINE_SIZE);
	/* Sticky overflow FIFO flag: while set, every later send of
	 * this pair also takes the target's overflow list, so the
	 * per-pair FIFO survives a ring that filled mid-burst.
	 * Written only under the target's overflow lock (both sides),
	 * read without the lock as a fast-path hint only.
	 */
	volatile unsigned int ovf;
	/* Own cache line, clear of `ovf`: the slots ping-pong
	 * producer-write/consumer-clear on every lap, and sharing
	 * their first line with the fast-path hint read by every
	 * producer of this pair would ping-pong the hint too.
	 * [Ticket 004dc02ae4]
	 */
	struct uk_xcpu_msg *
	    slots[UK_XCPU_RSIZE] __align(UK_ARCH_CACHE_LINE_SIZE);
} __align(UK_ARCH_CACHE_LINE_SIZE);

/* One cache line per word so different targets' notifications and
 * halt intents never share a line.
 */
struct uk_xcpu_word {
	volatile __u64 v;
	char pad[UK_ARCH_CACHE_LINE_SIZE - sizeof(__u64)];
} __align(UK_ARCH_CACHE_LINE_SIZE);

/* Per-target overflow ingress: foreign producers append under the
 * target's lock (interrupts off); the target splices the whole list
 * out under the same lock and runs it without holding anything.
 * All three fields are target-owned traffic behind one lock, so they
 * share a line on purpose; the struct alignment keeps that line from
 * straddling into the next target's row (the compiler pads the size
 * up, so no manual padding is needed). [Ticket 004dc02ae4]
 */
struct uk_xcpu_ovf {
	struct __spinlock lock;
	struct uk_list_head list;
	volatile unsigned int count;
} __align(UK_ARCH_CACHE_LINE_SIZE);

/* Consumer-private drain guard + producer-private deferred-wake mask:
 * `in_drain` prevents an IPI handler from re-entering a drain already
 * in flight on the same CPU. `retry_wake` records targets whose
 * coalesced IPI the PAL refused after this CPU published a message
 * and consumed the target's halt token: the notification is owed and
 * this CPU retries it at its next scheduler entry or pre-halt pass
 * (see uk_xcpu_wake_retry()). Only the owning CPU touches either
 * field, with maskable interrupts off where it matters.
 */
struct uk_xcpu_dctx {
	volatile __u64 retry_wake;
	unsigned char in_drain;
	char pad[UK_ARCH_CACHE_LINE_SIZE - sizeof(__u64) - 1];
} __align(UK_ARCH_CACHE_LINE_SIZE);

/*
 * Transport counters live one cache line per CPU, indexed by the
 * owner. As one global struct they were a hot line hammered by
 * `uk_fetch_add` on every send and every drained message, so every
 * pair's producer and consumer fought for the same line - exactly
 * the cross-CPU traffic the SPSC rings exist to remove. [Ticket
 * 004dc02ae4]
 *
 * A row is written only by its owning CPU, and per field the writers
 * are mutually exclusive by construction:
 *   - `sent`/`overflowed`: `uk_xcpu_send()` only, which holds
 *     interrupts off from source selection through the bump;
 *   - `ipi_sent`/`notify_failed`/`notify_recovered`: send() and
 *     `uk_xcpu_wake_retry()`, both bumping inside an IRQ-off window;
 *   - `drained`: only inside a drain, guarded by `dctx.in_drain`, so
 *     a same-CPU nested drain (IPI) returns before reaching a
 *     counter;
 *   - `halts`: the pre-halt pass only, interrupts masked;
 *   - `ipi_rx`: the IPI handler only.
 * NMI callers are unsupported by the transport anyway, so no bump can
 * be torn on its own CPU and the increments need no atomic RMW. The
 * snapshot functions read every row: an unsynchronized sum may lag a
 * bump in flight (as the relaxed global counters could), but each
 * bump completes before its own CPU's next SEQ_CST handshake, so
 * delta checks across a delivery barrier are exact.
 */
UK_CTASSERT(sizeof(struct uk_xcpu_stats) <= UK_ARCH_CACHE_LINE_SIZE);
struct uk_xcpu_stats_cpu {
	struct uk_xcpu_stats s;
} __align(UK_ARCH_CACHE_LINE_SIZE);

static struct uk_xcpu_pair uk_xcpu_pairs[UK_XCPU_NCPUS][UK_XCPU_NCPUS] __align(
    UK_ARCH_CACHE_LINE_SIZE);
static struct uk_xcpu_word uk_xcpu_pending[UK_XCPU_NCPUS];
static struct uk_xcpu_word uk_xcpu_halting[UK_XCPU_NCPUS];
static struct uk_xcpu_ovf uk_xcpu_ovf[UK_XCPU_NCPUS];
static struct uk_xcpu_dctx uk_xcpu_dctx[UK_XCPU_NCPUS];
static struct uk_xcpu_stats_cpu uk_xcpu_stats[UK_XCPU_NCPUS];

static __spinlock uk_xcpu_init_lock;
static volatile int uk_xcpu_ready;

unsigned int uk_xcpu_self(void)
{
	return (unsigned int)uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
}

int uk_xcpu_work_pending(void)
{
	unsigned int me = uk_xcpu_self();

	if (unlikely(!uk_load_n(&uk_xcpu_ready) || me >= UK_XCPU_NCPUS))
		return 0;
	return uk_load_n(&uk_xcpu_pending[me].v) != 0;
}

int uk_xcpu_target_halting(unsigned int cpu)
{
	if (unlikely(!uk_load_n(&uk_xcpu_ready) ||
		     cpu >= CONFIG_UKPLAT_CPU_MAXCOUNT))
		return 0;
	return uk_load_n(&uk_xcpu_halting[cpu].v) != 0;
}

void uk_xcpu_get_stats(struct uk_xcpu_stats *st)
{
	unsigned int i;

	if (!st)
		return;
	st->sent = st->overflowed = st->drained = 0;
	st->ipi_sent = st->ipi_rx = st->halts = 0;
	st->notify_failed = st->notify_recovered = 0;
	for (i = 0; i < UK_XCPU_NCPUS; i++) {
		st->sent += uk_load_n(&uk_xcpu_stats[i].s.sent);
		st->overflowed += uk_load_n(&uk_xcpu_stats[i].s.overflowed);
		st->drained += uk_load_n(&uk_xcpu_stats[i].s.drained);
		st->ipi_sent += uk_load_n(&uk_xcpu_stats[i].s.ipi_sent);
		st->ipi_rx += uk_load_n(&uk_xcpu_stats[i].s.ipi_rx);
		st->halts += uk_load_n(&uk_xcpu_stats[i].s.halts);
		st->notify_failed +=
		    uk_load_n(&uk_xcpu_stats[i].s.notify_failed);
		st->notify_recovered +=
		    uk_load_n(&uk_xcpu_stats[i].s.notify_recovered);
	}
}

int uk_xcpu_get_cpu_stats(unsigned int cpu, struct uk_xcpu_stats *st)
{
	if (!st || cpu >= UK_XCPU_NCPUS)
		return -EINVAL;
	st->sent = uk_load_n(&uk_xcpu_stats[cpu].s.sent);
	st->overflowed = uk_load_n(&uk_xcpu_stats[cpu].s.overflowed);
	st->drained = uk_load_n(&uk_xcpu_stats[cpu].s.drained);
	st->ipi_sent = uk_load_n(&uk_xcpu_stats[cpu].s.ipi_sent);
	st->ipi_rx = uk_load_n(&uk_xcpu_stats[cpu].s.ipi_rx);
	st->halts = uk_load_n(&uk_xcpu_stats[cpu].s.halts);
	st->notify_failed = uk_load_n(&uk_xcpu_stats[cpu].s.notify_failed);
	st->notify_recovered =
	    uk_load_n(&uk_xcpu_stats[cpu].s.notify_recovered);

	return 0;
}

static int uk_xcpu_ipi_rx(void *args __maybe_unused)
{
	unsigned int me = uk_xcpu_self();

	if (likely(me < UK_XCPU_NCPUS))
		uk_xcpu_stats[me].s.ipi_rx++;
	uk_xcpu_drain_self();

	return 1;
}

int uk_xcpu_init(void)
{
	unsigned long flags;
	unsigned int i;
	int rc = 0;

	if (uk_load_n(&uk_xcpu_ready))
		return 0;

	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&uk_xcpu_init_lock);
	if (!uk_load_n(&uk_xcpu_ready)) {
		for (i = 0; i < UK_XCPU_NCPUS; i++) {
			UK_INIT_LIST_HEAD(&uk_xcpu_ovf[i].list);
			ukarch_spin_init(&uk_xcpu_ovf[i].lock);
		}
		/* An unregistered interrupt cannot safely wake a halted CPU.
		 * Do not publish readiness or accept messages on failure.
		 */
		rc = uk_intctlr_irq_register(CONFIG_LIBUKXCPU_IPC_IRQ,
					     uk_xcpu_ipi_rx, NULL);
		if (rc) {
			uk_pr_warn(
			    "ukxcpu: IPI IRQ %d registration failed (%d)\n",
			    CONFIG_LIBUKXCPU_IPC_IRQ, rc);
			goto out_unlock;
		}
		uk_arch_wmb();
		uk_store_n(&uk_xcpu_ready, 1);
	}
out_unlock:
	ukarch_spin_unlock(&uk_xcpu_init_lock);
	uk_lcpu_restore_irqf(flags);

	return rc;
}

#if CONFIG_LIBUKXCPU_TEST
extern void uk_xcpu_test_producer_hook(void);
/* Force the next raise attempts to fail without touching the ICR:
 * simulates a PAL that does not accept the command, exactly the
 * -EBUSY-after-publish case the deferred-wake retry must survive.
 */
extern int uk_xcpu_test_ipi_fail(void);
#endif

/* Raise the coalesced IPI on `dst`'s LAPIC. */
static int xcpu_raise(unsigned int dst)
{
#if CONFIG_LIBUKXCPU_TEST
	if (uk_xcpu_test_ipi_fail())
		return -EBUSY;
#endif
	return uk_pal_except_send_ipi(uk_pcpuvar_lval(dst, uk_pcpuvar_cpu_id),
				      CONFIG_LIBUKXCPU_IPC_IRQ);
}

/* Retry the coalesced IPIs this CPU owed but the PAL refused:
 * `uk_xcpu_send()` publishes the message, consumes the target's halt
 * token, and then a failed raise leaves the token spent with no
 * interrupt in flight. The pending bit is durable, so the message is
 * safe; what is owed is the wake. Record the target here and retry it
 * from this CPU's next scheduler entry or pre-halt pass. Sending an
 * extra IPI to a target that has meanwhile woken (or been woken by a
 * later successful sender) is harmless: the handler drains and finds
 * nothing. A target that went fully offline cannot receive anything
 * anymore, so its bit is dropped with the same semantics as any other
 * traffic it left behind.
 */
void uk_xcpu_wake_retry(void)
{
	unsigned int me = uk_xcpu_self();
	struct uk_xcpu_dctx *d = &uk_xcpu_dctx[me];
	unsigned long flags;
	__u64 owed;

	if (unlikely(!uk_load_n(&uk_xcpu_ready) || me >= UK_XCPU_NCPUS))
		return;
	if (uk_load_n(&d->retry_wake) == 0)
		return;

	/* Take the whole mask: a concurrent send on this CPU cannot
	 * race (same CPU), and maskable-IRQ senders are serialized by
	 * the IRQ-off window, so this is a plain ownership exchange.
	 */
	flags = uk_lcpu_save_irqf();
	owed = uk_exchange_n(&d->retry_wake, 0);
	while (owed) {
		unsigned int dst = __builtin_ctzll(owed);
		struct uk_lcpu *lcpu = &uk_pcpuvar_lval(dst, uk_lcpus);

		owed &= ~((__u64)1 << dst);
		if (uk_load_n(&lcpu->state) < UK_LCPU_STATE_INIT)
			continue;
		if (xcpu_raise(dst) == 0) {
			uk_xcpu_stats[me].s.ipi_sent++;
			uk_xcpu_stats[me].s.notify_recovered++;
		} else {
			/* Still owed: keep the bit for a later pass. */
			uk_or(&d->retry_wake, (__u64)1 << dst);
		}
	}
	uk_lcpu_restore_irqf(flags);
}

/* Publish into the pair ring. Only ever called by the pair's
 * producer; `tail` and the slot write are ours, `head` is a
 * read-only hint from the consumer.
 */
static int xcpu_push_ring(struct uk_xcpu_pair *p, struct uk_xcpu_msg *msg)
{
	unsigned int tail = uk_load_n(&p->tail);
	unsigned int head = uk_load_n(&p->head);

	UK_ASSERT(uk_lcpu_irqs_disabled());
#if CONFIG_LIBUKXCPU_TEST
	uk_xcpu_test_producer_hook();
#endif
	if (tail - head >= UK_XCPU_RSIZE)
		return 0;
	p->slots[tail & UK_XCPU_RMASK] = msg;
	uk_arch_wmb();
	uk_store_n(&p->tail, tail + 1);

	return 1;
}

int uk_xcpu_send(unsigned int dst, struct uk_xcpu_msg *msg)
{
	struct uk_xcpu_pair *p;
	unsigned long flags;
	unsigned int src;

	if (unlikely(!uk_load_n(&uk_xcpu_ready)) && uk_xcpu_init())
		return -ENODEV;
	if (!msg || !msg->fn)
		return -EINVAL;

	/* A thread and an interrupt on the same CPU are not two independent
	 * ring producers: serialize them from source selection through
	 * publication and notification. This also prevents CPU migration
	 * while the producer slot is in use. NMI callers are unsupported.
	 */
	flags = uk_lcpu_save_irqf();
	src = uk_xcpu_self();
	if (src >= UK_XCPU_NCPUS || dst >= UK_XCPU_NCPUS || dst == src) {
		uk_lcpu_restore_irqf(flags);
		return -EINVAL;
	}

	p = &uk_xcpu_pairs[src][dst];
	if (likely(!uk_load_n(&p->ovf)) && xcpu_push_ring(p, msg)) {
		uk_xcpu_stats[src].s.sent++;
	} else {
		/* Overflow path (also the retry point when a producer
		 * lost a race against a consumer clearing the sticky
		 * flag): re-check space under the target's lock to
		 * keep the per-pair FIFO rule "while ovf is set, all
		 * pair traffic flows through the list".
		 */
		ukarch_spin_lock(&uk_xcpu_ovf[dst].lock);
		if (!uk_load_n(&p->ovf) && xcpu_push_ring(p, msg)) {
			ukarch_spin_unlock(&uk_xcpu_ovf[dst].lock);
			uk_xcpu_stats[src].s.sent++;
		} else {
			uk_list_add_tail(&msg->link, &uk_xcpu_ovf[dst].list);
			uk_store_n(&uk_xcpu_ovf[dst].count,
				   uk_load_n(&uk_xcpu_ovf[dst].count) + 1);
			uk_store_n(&p->ovf, 1);
			ukarch_spin_unlock(&uk_xcpu_ovf[dst].lock);
			uk_xcpu_stats[src].s.overflowed++;
		}
	}

	/* Publish the hint with a full fence, then check the target's
	 * halt intent: see the Dekker argument at the top of this
	 * file. Only a target that armed a halt needs (and gets) an
	 * IPI; everything else drains at its own next drain point.
	 */
	uk_or(&uk_xcpu_pending[dst].v, (__u64)1 << src);
	if (uk_exchange_n(&uk_xcpu_halting[dst].v, 0)) {
		/* Skip CPUs that went away: a HALTED/OFFLINE target
		 * cannot take an IPI, and its messages (if any) stay
		 * where they are, like everything else it left behind.
		 */
		struct uk_lcpu *lcpu = &uk_pcpuvar_lval(dst, uk_lcpus);

		if (uk_load_n(&lcpu->state) >= UK_LCPU_STATE_INIT) {
			if (xcpu_raise(dst) == 0) {
				uk_xcpu_stats[src].s.ipi_sent++;
			} else {
				/* The token is spent and no interrupt
				 * is in flight: the wake is owed. The
				 * message itself is safe (published,
				 * pending bit durable); hand the retry
				 * to this CPU's deferred-wake mask.
				 */
				uk_or(&uk_xcpu_dctx[src].retry_wake,
				      (__u64)1 << dst);
				uk_xcpu_stats[src].s.notify_failed++;
			}
		}
	}

	uk_lcpu_restore_irqf(flags);
	return 0;
}

static int xcpu_drain_pair(unsigned int src, unsigned int dst)
{
	struct uk_xcpu_pair *p = &uk_xcpu_pairs[src][dst];
	struct uk_xcpu_msg *msg;
	unsigned int head, tail;
	int work = 0;

	for (;;) {
		/* Reload `head` every lap: it is consumer-private,
		 * but a same-CPU nested drain (IPI) returning early
		 * must not let this loop use a stale value.
		 */
		head = uk_load_n(&p->head);
		tail = uk_load_n(&p->tail);
		if (head == tail)
			break;
		msg = p->slots[head & UK_XCPU_RMASK];
		UK_ASSERT(msg);
		p->slots[head & UK_XCPU_RMASK] = NULL;
		uk_store_n(&p->head, head + 1);
		/* Count at dequeue, immediately before dispatch: the
		 * bump is then program-ordered before anything the
		 * callback publishes (receiver counters, acks), so a
		 * delta check across a delivery barrier sees it
		 * committed. [Ticket 004dc02ae4]
		 */
		uk_xcpu_stats[dst].s.drained++;
		/* Callback contract: runs here, on the destination
		 * CPU. `<uk/xcpu.h>` documents the rules.
		 */
		msg->fn(msg);
		work = 1;
	}

	return work;
}

/* Overflow batch take: detach the whole list without dispatching.
 * Entries published before the splice end up in `batch`; the sticky
 * flags stay set, so no latched pair can publish to its ring until
 * the batch is dispatched below.
 */
static void xcpu_ovf_take(unsigned int dst, struct uk_list_head *batch)
{
	struct uk_xcpu_ovf *o = &uk_xcpu_ovf[dst];
	unsigned long flags;

	UK_INIT_LIST_HEAD(batch);
	if (uk_load_n(&o->count) == 0)
		return;

	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&o->lock);
	if (uk_load_n(&o->count) != 0) {
		uk_list_splice_init(&o->list, batch);
		uk_store_n(&o->count, 0);
	}
	ukarch_spin_unlock(&o->lock);
	uk_lcpu_restore_irqf(flags);
}

/* Dispatch a taken batch, then restart the ring rule - but only if
 * no producer latched a new list entry while the batch was in
 * flight; if one did, the latch must stay up until a later batch
 * takes it, or a newer ring message could overtake the stranded
 * entry.
 */
static int xcpu_ovf_run(unsigned int dst, struct uk_list_head *batch)
{
	struct uk_xcpu_ovf *o = &uk_xcpu_ovf[dst];
	struct uk_list_head *entry, *tmp;
	struct uk_xcpu_msg *msg;
	unsigned long flags;
	unsigned int i;
	int work = 0;

	/* Run detached: no lock is held across a callback. */
	uk_list_for_each_safe(entry, tmp, batch)
	{
		msg = uk_list_entry(entry, struct uk_xcpu_msg, link);
		uk_list_del(entry);
		uk_xcpu_stats[dst].s.drained++;
		msg->fn(msg);
		work = 1;
	}

	if (!work)
		return 0;

	flags = uk_lcpu_save_irqf();
	ukarch_spin_lock(&o->lock);
	if (uk_load_n(&o->count) == 0)
		for (i = 0; i < UK_XCPU_NCPUS; i++)
			uk_store_n(&uk_xcpu_pairs[i][dst].ovf, 0);
	ukarch_spin_unlock(&o->lock);
	uk_lcpu_restore_irqf(flags);

	return work;
}

/* One drain pass, in three phases:
 *
 *  1. Take the overflow batch (no dispatch yet).
 *  2. Drain every pair ring. The ring-first claim: batch entries all
 *     predate the splice; a pair with a non-empty batch is latched,
 *     and the latch blocks its ring pushes until phase 3 clears it,
 *     so whatever the rings hold now is older than the batch -
 *     including ring entries that only became visible after this
 *     phase started, as those are newer than the spliced entries of
 *     their own pair but were pushed before its latch... which the
 *     latch forbids. Rings therefore run strictly first.
 *  3. Dispatch the batch, then clear the latch (if untouched).
 *
 * Ring callbacks from phase 2 cannot re-enter the drain (the
 * `in_drain` guard covers same-CPU re-entry, and callbacks run on
 * this CPU by contract), so the phases never interleave.
 */
static int xcpu_drain_scan(unsigned int me)
{
	struct uk_list_head batch;
	unsigned int src;
	int work;

	xcpu_ovf_take(me, &batch);

	work = 0;
	for (src = 0; src < UK_XCPU_NCPUS; src++) {
		if (src == me)
			continue;
		if (xcpu_drain_pair(src, me))
			work = 1;
	}
	if (xcpu_ovf_run(me, &batch))
		work = 1;

	return work;
}

#if CONFIG_LIBUKXCPU_TEST
/* Test-only synchronization at the empty-scan/hint-exchange seam. */
extern int uk_xcpu_test_empty_hook(unsigned int cpu, unsigned int pass);
#endif

/* Drain until a scan found nothing and no new hint arrived; `bounded`
 * caps the passes for schedule-entry use.
 */
static void xcpu_drain_run(unsigned int me, int bounded)
{
	int pass = 0;

	uk_exchange_n(&uk_xcpu_pending[me].v, 0);
	for (;;) {
		int work = xcpu_drain_scan(me);

		if (work) {
			if (bounded && ++pass >= UK_XCPU_DRAIN_PASSES) {
				/* A scan may have missed a concurrent
				 * publisher. */
				uk_or(&uk_xcpu_pending[me].v, ~(__u64)0);
				break;
			}
			continue;
		}
		/* A no-work scan may still trail a hint bit: the
		 * producer publishes first and sets the bit after, so
		 * a bit set while this drain was busy (its message
		 * already taken by this drain) would keep a plain
		 * load check spinning forever. Clear-and-test instead:
		 * a bit we take away here is either already drained
		 * (the next scan below confirms nothing) or backs a
		 * message this very pass will still be behind, and a
		 * bit set after this exchange belongs to the next
		 * round. The atomic RMW is the fence that orders it
		 * against concurrent publishes.
		 */
#if CONFIG_LIBUKXCPU_TEST
		if (bounded && uk_xcpu_test_empty_hook(me, pass))
			uk_or(&uk_xcpu_pending[me].v, (__u64)1);
#endif
		if (uk_exchange_n(&uk_xcpu_pending[me].v, 0) == 0)
			break;
		if (bounded && ++pass >= UK_XCPU_DRAIN_PASSES) {
			/* The exchange consumed a hint that may describe a
			 * message published after our scan. Preserve a hint
			 * for the next scheduler or pre-halt drain.
			 */
			uk_or(&uk_xcpu_pending[me].v, ~(__u64)0);
			break;
		}
	}
}

void uk_xcpu_drain_self(void)
{
	unsigned int me = uk_xcpu_self();

	if (unlikely(!uk_load_n(&uk_xcpu_ready) || me >= UK_XCPU_NCPUS))
		return;
	/* The guard is same-CPU traffic that an IPI can meet mid
	 * update (schedule-entry drains run with interrupts live), so
	 * it is read and written with the compiler-visible one-shot
	 * accessors, not plain loads the compiler may split, merge or
	 * delay. [Ticket 004dc02ae4]
	 */
	if (UK_READ_ONCE(uk_xcpu_dctx[me].in_drain))
		return;
	UK_WRITE_ONCE(uk_xcpu_dctx[me].in_drain, 1);
	xcpu_drain_run(me, 1);
	UK_WRITE_ONCE(uk_xcpu_dctx[me].in_drain, 0);
}

int uk_xcpu_halt_pre(void)
{
	unsigned int me = uk_xcpu_self();

	if (unlikely(!uk_load_n(&uk_xcpu_ready) || me >= UK_XCPU_NCPUS))
		return 0;

	/* Do not sleep owing a wake: a notification this CPU failed to
	 * raise must reach the target before this CPU stops running,
	 * so the target's wait is bounded by the retry pass below (or
	 * by the target's own bounded halt) instead of by this CPU's
	 * next unrelated wake. [Ticket 684061b6f5]
	 */
	uk_xcpu_wake_retry();

	/* Publish the halt intent with a full fence before reading
	 * the hint: this is the consumer side of the Dekker pair with
	 * `uk_xcpu_send()`. The flag is a one-shot wake token: the
	 * first sender of a halt window consumes it and raises the
	 * single coalesced IPI; the rest of that burst rides the one
	 * wake (handler drain, post-halt drain, schedule entries),
	 * never a per-message notification.
	 */
	uk_exchange_n(&uk_xcpu_halting[me].v, 1);
	if (uk_load_n(&uk_xcpu_pending[me].v) == 0) {
		uk_xcpu_stats[me].s.halts++;
		return 0;
	}

	uk_exchange_n(&uk_xcpu_halting[me].v, 0);
	if (!UK_READ_ONCE(uk_xcpu_dctx[me].in_drain)) {
		UK_WRITE_ONCE(uk_xcpu_dctx[me].in_drain, 1);
		xcpu_drain_run(me, 0);
		UK_WRITE_ONCE(uk_xcpu_dctx[me].in_drain, 0);
	}

	return 1;
}

void uk_xcpu_halt_post(void)
{
	unsigned int me = uk_xcpu_self();

	if (unlikely(!uk_load_n(&uk_xcpu_ready) || me >= UK_XCPU_NCPUS))
		return;

	/* The halt intent is no longer true the moment the halt
	 * returned; anything that raced in while halted (or woke us
	 * with this very IPI) is taken now.
	 */
	uk_exchange_n(&uk_xcpu_halting[me].v, 0);
	if (uk_load_n(&uk_xcpu_pending[me].v) != 0)
		uk_xcpu_drain_self();
}
