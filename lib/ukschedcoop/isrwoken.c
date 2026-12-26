/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
#include "schedcoop.h"

void schedcoop_thread_woken_isr(struct uk_sched *s, struct uk_thread *t)
{
	UK_ASSERT(uk_lcpu_irqs_disabled());

	/* May run for a scheduler of another CPU (an ISR on this CPU
	 * wakes a thread that belongs elsewhere). The shared operations
	 * serialize on the target scheduler's queue lock. [Ticket
	 * 0b5fc23821]
	 */
	schedcoop_thread_woken_ops(s, t);
}