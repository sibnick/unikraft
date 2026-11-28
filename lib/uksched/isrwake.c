/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
#include <uk/isr/sched.h>
#include <uk/isr/thread.h>
#include <uk/sched_impl.h>

void uk_thread_wake_isr(struct uk_thread *thread)
{
	unsigned long flags, lock_flags;

	flags = uk_lcpu_save_irqf();
	/* Same discipline as `uk_thread_wake()`: hold the migration
	 * lock so this wake cannot interleave with an affinity move of
	 * the target thread on another CPU. The migration lock is only
	 * ever held for bounded, interrupt-off list surgery, so
	 * waiting for it from an ISR is safe. [Ticket 0b5fc23821]
	 */
	lock_flags = uk_sched_migration_lock_acquire();
	if (!uk_thread_is_runnable(thread)) {
		uk_thread_set_runnable(thread);
		if (thread->sched)
			/* The woken operation consumes the wakeup
			 * deadline under the scheduler's queue lock:
			 * this wake may target the scheduler of a
			 * different CPU. [Ticket 0b5fc23821]
			 */
			uk_sched_thread_woken_isr(thread);
		else
			thread->wakeup_time = 0LL;
	}
	uk_sched_migration_lock_release(lock_flags);
	uk_lcpu_restore_irqf(flags);
}