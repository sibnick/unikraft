/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * uk_xcpu: lock-free cross-CPU message transport. [Ticket 684061b6f5]
 *
 * SHAPE
 *   One strictly single-producer/single-consumer ring per ordered CPU
 *   pair (src -> dst) in statically reserved storage: a producer only
 *   ever writes `tail` and the slots of its own pair, the consumer
 *   only ever writes `head`. No CAS and no locks on the fast path. A
 *   per-target pending bitmask (one bit per producer CPU) marks that
 *   the target has undrained work. Notification is one coalesced IPI
 *   vector, raised only while the target CPU has armed its halt
 *   intent - i.e. it is halted or on the way to halting. A busy
 *   target is not kicked: it drains at the next scheduler entry and
 *   at the pre-halt check instead, so one IPI batches everything
 *   enqueued during a single wake episode.
 *
 * CONTRACT (fire-and-forget)
 *   - `uk_xcpu_send()` never waits for the target or for callback
 *     completion. The overflow path takes an IRQ-off spinlock, so it
 *     may spin on another producer/consumer holding that lock. Callers
 *     must not hold locks that would invert with the overflow lock.
 *     Maskable IRQ re-entry is serialized; NMI callers are unsupported.
 *     It must not be called with `dst` naming the calling CPU;
 *     same-CPU senders act on the message directly.
 *   - Once sent, the message belongs to the destination. The
 *     callback runs on the target CPU - in IPI context, at scheduler
 *     entry, or in the pre-/post-halt path, possibly with interrupts
 *     masked. It must not sleep or force a reschedule; it may take
 *     interrupts-disabled spinlocks of its own. When the callback
 *     returns, the message is dead as far as the producer is
 *     concerned: only the callback may free or recycle it.
 *   - Delivery is eventual, never immediate. Enqueue order is FIFO
 *     per (src, dst) pair - including messages routed through the
 *     overflow fallback - but the transport implies NO completion:
 *     completion protocols (e.g. the TLB-shootdown generation/epoch
 *     ack) stay with their consumers and layer their own ack on top.
 *     A notification the platform refuses (-EBUSY from the LAPIC
 *     layer after the publish) never loses a message: the pending
 *     bit is durable, the producer CPU retries the wake from its next
 *     scheduler entry or pre-halt pass (`notify_failed` /
 *     `notify_recovered` stats), and a halted target is additionally
 *     bounded by its own idle-poll wake. [Ticket 684061b6f5]
 *   - When a pair's ring is full, the message falls back to a
 *     per-target overflow list behind a per-target interrupts-off
 *     spinlock, counted in the stats. While a pair has overflowed
 *     messages pending, later sends of the same pair also take the
 *     list, so the per-pair FIFO survives a full ring.
 */

#ifndef __UK_XCPU_H__
#define __UK_XCPU_H__

#include <uk/config.h>

#if CONFIG_HAVE_SMP

#include <uk/arch/types.h>
#include <uk/list.h>
#include <uk/plat/config.h>

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

struct uk_xcpu_msg;

/*
 * A cross-CPU message. Fill in `fn` (required) and `arg` before sending.
 * The callback may run before `uk_xcpu_send()` returns: after beginning
 * a successful send the caller must not touch the message again. The
 * caller retains ownership if the call returns an error. `link` is
 * transport-private (overflow list).
 */
struct uk_xcpu_msg {
	/* Runs on the destination CPU; see the contract above. */
	void (*fn)(struct uk_xcpu_msg *msg);
	void *arg;
	struct uk_list_head link;
};

/*
 * Monotonic transport counters (informational). The image keeps one
 * cache-line row per CPU and bumps it locally (no cross-CPU atomic);
 * `uk_xcpu_get_stats()` sums the rows, so totals stay accurate across
 * CPUs, while `uk_xcpu_get_cpu_stats()` exposes a single row for
 * attribution checks. [Ticket 004dc02ae4]
 */
struct uk_xcpu_stats {
	__u64 sent;		/* messages published into pair rings */
	__u64 overflowed;	/* messages routed to overflow lists */
	__u64 drained;		/* messages dequeued for callback run */
	__u64 ipi_sent;		/* coalesced IPIs raised by this image */
	__u64 ipi_rx;		/* coalesced IPIs taken by this image */
	__u64 halts;		/* halts entered (armed pre-halt passes) */
	__u64 notify_failed;	/* raises the PAL refused after a publish */
	__u64 notify_recovered; /* deferred retries that got through */
};

/*
 * Bring the transport up on the calling CPU. Idempotent: the first
 * instance across the image registers the coalesced IPI handler and
 * initializes the shared statics; later calls are cheap. Safe to call
 * after `uk_intctlr` is up (per-CPU scheduler creation does it).
 * Returns 0 on success or negative errno if the IPI handler could not
 * be registered; no messages are accepted while initialization fails.
 */
int uk_xcpu_init(void);

/*
 * Send `msg` to CPU `dst` without waiting. Returns 0 on success
 * (the message is queued in the pair ring or on the target's
 * overflow list), -EINVAL on bad arguments, negative errno if the
 * transport is not functional. Never waits for delivery; a full ring
 * falls back to the counted IRQ-off overflow spinlock/list.
 */
int uk_xcpu_send(unsigned int dst, struct uk_xcpu_msg *msg);

/* Non-zero while `cpu` has armed its halt intent (between the
 * pre-halt check and the halt returning). Observation only: the
 * answer is stale the moment it is returned; the transport itself
 * never asks the target and keeps the Dekker pairing internally.
 * Returns 0 for an out-of-range or not-yet-ready cpu.
 */
int uk_xcpu_target_halting(unsigned int cpu);

/* Index of the calling CPU ([0, CONFIG_UKPLAT_CPU_MAXCOUNT)). */
unsigned int uk_xcpu_self(void);

/* 1 if this CPU has a pending-bit hint set (cheap scheduler hook
 * gate); 0 otherwise. A 0 only says "no hint", not a proof of empty
 * rings: full drains scan the real indices.
 */
int uk_xcpu_work_pending(void);

/* Drain this CPU's rings and its overflow list. Bounded work per
 * call; leftovers wait for the next drain point (schedule entry,
 * pre-halt check, coalesced IPI). Re-entrant-safe: a nested call
 * (e.g. an IPI landing mid-drain) returns immediately and the outer
 * pass picks the work up. No-op before a successful `uk_xcpu_init()`.
 */
void uk_xcpu_drain_self(void);

/* Retry coalesced IPIs this CPU owed but the PAL refused after a
 * publish (`notify_failed`). Cheap fast path when nothing is owed.
 * Called at every scheduler entry and from `uk_xcpu_halt_pre()`; the
 * pending-bit durability plus the target's bounded halt make delivery
 * independent of this retry, but the retry removes the target's
 * dependence on its own wake cadence. [Ticket 684061b6f5]
 */
void uk_xcpu_wake_retry(void);

/*
 * Pre-halt drain + Dekker pairing with `uk_xcpu_send()`. Call with
 * interrupts masked, right before arming a real halt: publishes this
 * CPU's halt intent, and either finds and drains pending work
 * (returns 1: do NOT halt, re-evaluate the run loop) or returns 0 so
 * the halt may proceed with the intent armed - any sender that
 * enqueues afterwards sees the intent and raises the coalesced IPI.
 */
int uk_xcpu_halt_pre(void);

/* Clear the halt intent after a halt returned and drain anything that
 * raced in while halted.
 */
void uk_xcpu_halt_post(void);

/* Snapshot the transport counters: the sum over all CPUs' rows.
 * Concurrent rows may lag an in-flight bump by an instant; across a
 * delivery barrier the deltas are exact.
 */
void uk_xcpu_get_stats(struct uk_xcpu_stats *st);

/* Snapshot one CPU's counter row. Returns 0, or -EINVAL for a
 * null `st` or an out-of-range cpu (the row of a CPU that never ran
 * stays zero).
 */
int uk_xcpu_get_cpu_stats(unsigned int cpu, struct uk_xcpu_stats *st);

#ifdef __cplusplus
}
#endif /* __cplusplus */

#endif /* CONFIG_HAVE_SMP */
#endif /* !__UK_XCPU_H__ */
