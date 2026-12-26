/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Costin Lupu <costin.lupu@cs.pub.ro>
 *          Simon Kuenzer <simon.kuenzer@neclab.eu>
 *
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 * Copyright (c) 2022, NEC Laboratories GmbH, NEC Corrporation,
 *                     All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <stdlib.h>
#include <string.h>
#include <sys/membarrier.h>
#include <uk/plat/config.h>
#include <uk/plat/time.h>
#include <uk/alloc.h>
#include <uk/lcpu.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/syscall.h>
#include <uk/wait.h>
#include <uk/pcpuvar.h>

struct uk_sched *uk_sched_head;

__uk_pcpuvar struct uk_thread *__uk_sched_thread_current;

int uk_sched_register(struct uk_sched *s)
{
	struct uk_sched *this = uk_sched_head;

	if (!uk_sched_head) {
		uk_sched_head = s;
		s->next = NULL;
		return 0;
	}

	while (this && this->next)
		this = this->next;
	this->next = s;
	s->next = NULL;
	return 0;
}

struct uk_thread *uk_sched_thread_create_fn0(struct uk_sched *s,
					     uk_thread_fn0_t fn0,
					     size_t stack_len,
					     size_t auxstack_len, bool no_uktls,
					     bool no_ectx, const char *name,
					     void *priv, uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn0(
	    s->a, fn0, s->a_stack, stack_len, s->a_auxstack, auxstack_len,
	    no_uktls ? NULL : s->a_uktls, no_ectx, name, priv, dtor);
	if (!t)
		goto err_out;

	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

struct uk_thread *uk_sched_thread_create_fn1(struct uk_sched *s,
					     uk_thread_fn1_t fn1, void *argp,
					     size_t stack_len,
					     size_t auxstack_len, bool no_uktls,
					     bool no_ectx, const char *name,
					     void *priv, uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn1(
	    s->a, fn1, argp, s->a_stack, stack_len, s->a_auxstack, auxstack_len,
	    no_uktls ? NULL : s->a_uktls, no_ectx, name, priv, dtor);
	if (!t)
		goto err_out;

	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

struct uk_thread *uk_sched_thread_create_fn2(struct uk_sched *s,
					     uk_thread_fn2_t fn2, void *argp0,
					     void *argp1, size_t stack_len,
					     size_t auxstack_len, bool no_uktls,
					     bool no_ectx, const char *name,
					     void *priv, uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn2(s->a, fn2, argp0, argp1, s->a_stack, stack_len,
				 s->a_auxstack, auxstack_len,
				 no_uktls ? NULL : s->a_uktls, no_ectx, name,
				 priv, dtor);
	if (!t)
		goto err_out;

	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

int uk_sched_start(struct uk_sched *s)
{
	struct uk_thread *main_thread;
	uintptr_t tlsp;
	uintptr_t auxsp;
	int ret;

	UK_ASSERT(s);
	UK_ASSERT(s->sched_start);
	UK_ASSERT(!s->is_started);
	UK_ASSERT(!uk_thread_current()); /* No other thread runs */

	/* Allocate an `uk_thread` instance for current context
	 * NOTE: We assume that if we have a TLS pointer, it points to
	 *       an TLS that is derived from the Unikraft TLS template.
	 */
	tlsp = uk_lcpu_tlsp_get();
	auxsp = uk_pcpuvar_current_get(UK_LCPU_AUXSP_SYM);
	main_thread = uk_thread_create_bare(
	    s->a, 0x0, 0x0, auxsp, tlsp, !(!tlsp), false, "init", NULL, NULL);
	if (!main_thread) {
		ret = -ENOMEM;
		goto err_out;
	}
	main_thread->sched = s;

	/* Because `main_thread` acts as container for storing the current
	 * context, it does not have IP and SP set. We have to manually mark
	 * the thread as RUNNABLE.
	 */
	uk_thread_set_runnable(main_thread);
	/* `main_thread` is executing right now. Schedulers with affinity
	 * support maintain this flag in their pick path; the initial
	 * context never passes through a pick.
	 */
	uk_thread_set_executing(main_thread);

	/* Set main_thread as current scheduled thread */
	uk_pcpuvar_current_set(__uk_sched_thread_current, main_thread);

	/* Add main to the scheduler's thread list */
	UK_TAILQ_INSERT_TAIL(&s->thread_list, main_thread, thread_list);

	/* Enable scheduler, like time slicing, etc. and notify that `s`
	 * has an (already) scheduled thread
	 */
	/* Record which logical CPU runs this scheduler instance. Each
	 * CPU of an SMP runtime starts its own scheduler; the affinity
	 * code maps CPU masks onto schedulers through this binding.
	 */
	if (s->cpu_id < 0)
		s->cpu_id = uk_sched_current_cpu();

	ret = s->sched_start(s, main_thread);
	if (ret < 0)
		goto err_unset_thread_current;
	s->is_started = true;

#if CONFIG_LIBUKSCHED_STATS
	s->start_time = (__u64)ukplat_monotonic_clock();
#endif /* CONFIG_LIBUKSCHED_STATS */

	return 0;

err_unset_thread_current:
	uk_pcpuvar_current_set(__uk_sched_thread_current, NULL);
	uk_thread_release(main_thread);
err_out:
	return ret;
}

unsigned int uk_sched_thread_gc(struct uk_sched *sched)
{
	struct uk_thread *thread, *tmp, *freelist;
	unsigned int num = 0;
	unsigned long mflags;

	/* Cleanup finished threads.
	 * [Ticket c767807b0a] Detach under the migration lock: terminate()
	 * appends to this list under that lock from any CPU, so an
	 * unguarded walk here raced a concurrent self-exit elsewhere.
	 * Entries that another CPU is still executing (EXECUTING, set and
	 * cleared by the switch path under the queue lock) must stay on
	 * the list until their owner switches off: freeing them now is
	 * exactly the use-after-free the defer-release path prevents.
	 * Destructors and uk_thread_release run OUTSIDE the lock: a
	 * handler may wake a thread, and uk_thread_wake takes the
	 * migration lock itself (it is not recursive).
	 */
	freelist = NULL;
	mflags = uk_sched_migration_lock_acquire();
	UK_TAILQ_FOREACH_SAFE(thread, &sched->exited_threads, thread_list, tmp)
	{
		if (uk_thread_is_executing(thread))
			continue;

		UK_ASSERT(thread != uk_thread_current());
		UK_ASSERT(uk_thread_is_exited(thread));

		uk_pr_debug("%p: garbage collect thread %p (%s)\n", sched,
			    thread, thread->name ? thread->name : "<unnamed>");

		UK_TAILQ_REMOVE(&sched->exited_threads, thread, thread_list);
		/* Detached (exited, on no run queue): reuse the link. */
		thread->thread_list.tqe_next = freelist;
		freelist = thread;
	}
	uk_sched_migration_lock_release(mflags);

	while (freelist != NULL) {
		thread = freelist;
		freelist = thread->thread_list.tqe_next;
		if (thread->_gc_fn)
			thread->_gc_fn(thread, thread->_gc_argp);
		uk_thread_release(thread);
		++num;
	}

	return num;
}

void uk_sched_thread_terminate(struct uk_thread *thread)
{
	struct uk_sched *sched;
	unsigned long mflags;

	UK_ASSERT(thread);
	/* NOTE: The following assertion can also fail on a double-termination.
	 *       This can happen when the thread was already put on the
	 *       exited_thread list and waits for getting garbage collected.
	 *       Double-termination can be avoided by testing for the exited
	 *       flag.
	 */
	UK_ASSERT(thread->sched);

	sched = thread->sched;

	uk_pr_debug("%p: thread %p (%s) terminated\n", sched, thread,
		    thread->name ? thread->name : "<unnamed>");

	/* Take the migration lock across the whole ownership change:
	 * an affinity move or a work steal may be transferring this
	 * thread's scheduler bookkeeping on another CPU right now, and
	 * the `thread_list`/`exited_threads` links are shared between
	 * those moves and this path. Released before yielding: the
	 * lock is not recursive and the schedule path may take it.
	 */
	mflags = uk_sched_migration_lock_acquire();
	if (uk_thread_in_waitq(thread))
		uk_waitq_cancel(thread);
	/* remove from scheduling queue */
	uk_sched_thread_remove_locked(thread);

	if (thread == uk_thread_current()) {
		/* enqueue thread for garbage collecting */
		uk_pr_debug("%p: thread %p (%s) on gc list\n", sched, thread,
			    thread->name ? thread->name : "<unnamed>");
		UK_TAILQ_INSERT_TAIL(&sched->exited_threads, thread,
				     thread_list);
		uk_sched_migration_lock_release(mflags);

		/* Causes calling termination table. Run it OUTSIDE the
		 * migration lock: a handler may wake a thread (e.g. the
		 * ukboot shutdown request releases the init thread) and
		 * uk_thread_wake takes the migration lock itself - the
		 * lock is not recursive and nested acquisition deadlocks,
		 * even on a single CPU. [Ticket 78729e6f79]
		 */
		uk_thread_set_exited(thread);

		/* leave this thread */
		sched->yield(sched); /* we won't return */
		UK_CRASH("Unexpectedly returned to exited thread %p\n", thread);
	} else {
		/* KNOWN HAZARD [ticket c767807b0a]: if `thread` is current
		 * on ANOTHER CPU (EXECUTING), releasing it here frees the
		 * struct/stack/uKTLS under the running owner. A defer
		 * branch was tried and reverted: an exited-but-executing
		 * victim re-enters the scheduler (block/wake paths assert
		 * on the RUNNABLE/EXITED mix). Fixing this properly needs
		 * owner-CPU eviction, not a list hand-off.
		 */
		/* Same rule: set_exited's termination table and the
		 * release path below can both reach uk_thread_wake, so
		 * drop the migration lock first. The thread is already
		 * unlinked from the scheduler here (`sched` cleared),
		 * so no move or steal can observe it half-terminated.
		 * [Ticket 78729e6f79]
		 */
		uk_sched_migration_lock_release(mflags);
		uk_thread_set_exited(thread);

		/* free thread resources immediately */
		uk_thread_release(thread);
	}
}

/* This function has the __noreturn attribute set */
void uk_sched_thread_exit2(uk_thread_gc_t gc_fn, void *gc_argp)
{
	struct uk_thread *t = uk_thread_current();

	t->_gc_fn = gc_fn;
	t->_gc_argp = gc_argp;
	uk_sched_thread_terminate(t);
	UK_CRASH("Unexpectedly returned to exited thread %p\n", t);
}

/* This function has the __noreturn attribute set */
void uk_sched_thread_exit(void)
{
	uk_sched_thread_exit2(NULL, NULL);
}

void uk_sched_thread_sleep(__nsec nsec)
{
	struct uk_thread *thread;

	thread = uk_thread_current();
	uk_thread_block_timeout(thread, nsec);
	uk_sched_yield();
}

int uk_sched_thread_add_locked(struct uk_sched *s, struct uk_thread *t)
{
	unsigned long flags;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(t);
	UK_ASSERT(!t->sched);
	UK_ASSERT(uk_lcpu_irqs_disabled());

	/* Ownership bookkeeping runs under the migration lock (the
	 * caller holds it): it is the same lock as every affinity move
	 * and every work steal, so the scheduler's `thread_list` has
	 * exactly one mutator at a time across CPUs. [Ticket 8921c68fee]
	 */
	flags = uk_lcpu_save_irqf();

	/* Publish ownership before the thread becomes visible. A
	 * per-CPU scheduler means `thread_add` here can enqueue `t`
	 * onto a *foreign* CPU's run queue, and that CPU's pick may
	 * start the thread immediately - before this CPU finishes the
	 * bookkeeping below. If `t->sched` were still NULL at that
	 * moment, the first block or wake on the new CPU would
	 * dereference NULL or orphan the thread. With interrupts off
	 * locally this ordering is atomic for the new CPU's view: it
	 * either does not see the thread on its queue yet, or sees it
	 * with full ownership state. [Ticket 8921c68fee]
	 */
	t->sched = s;
	UK_TAILQ_INSERT_TAIL(&s->thread_list, t, thread_list);

	rc = s->thread_add(s, t);
	if (unlikely(rc < 0)) {
		UK_TAILQ_REMOVE(&s->thread_list, t, thread_list);
		t->sched = NULL;
	}
	uk_lcpu_restore_irqf(flags);
	return rc;
}

int uk_sched_thread_add(struct uk_sched *s, struct uk_thread *t)
{
	unsigned long mflags;
	int rc;

	mflags = uk_sched_migration_lock_acquire();
	rc = uk_sched_thread_add_locked(s, t);
	uk_sched_migration_lock_release(mflags);

	return rc;
}

int uk_sched_thread_remove_locked(struct uk_thread *t)
{
	unsigned long flags;
	struct uk_sched *s;

	UK_ASSERT(t);
	UK_ASSERT(t->sched);
	UK_ASSERT(uk_lcpu_irqs_disabled());

	/* Migration lock held by the caller: see
	 * `uk_sched_thread_add_locked()` for why the `thread_list`
	 * mutation needs it. [Ticket 8921c68fee]
	 */
	flags = uk_lcpu_save_irqf();
	s = t->sched;
	s->thread_remove(s, t);
	t->sched = NULL;
	UK_TAILQ_REMOVE(&s->thread_list, t, thread_list);
	uk_lcpu_restore_irqf(flags);
	return 0;
}

int uk_sched_thread_remove(struct uk_thread *t)
{
	unsigned long mflags;
	int rc;

	mflags = uk_sched_migration_lock_acquire();
	rc = uk_sched_thread_remove_locked(t);
	uk_sched_migration_lock_release(mflags);

	return rc;
}

UK_SYSCALL_R_DEFINE(int, sched_yield)
{
	uk_sched_yield();
	return 0;
}

void uk_sched_dumpk_threads(int klvl, struct uk_sched *s)
{
	struct uk_thread *t, *tmp;

	if (uk_sched_current() == s) {
		/* Let the scheduler update the thread execution time
		 * of the current thread with a forced context switch.
		 */
		uk_sched_yield();
	}

	uk_printk(klvl, "sched %p:\n", s);
	uk_sched_foreach_thread_safe(s, t, tmp)
	{
		uk_printk(klvl,
			  " + thread %p (%s), ctx: %p, "
			  "execution time: %"__PRInsec
			  ".%06"__PRInsec
			  "s, "
			  "flags: %c%c%c%c%c\n",
			  t, t->name ? t->name : "<unnamed>", &t->ctx,
			  ukarch_time_nsec_to_sec(t->exec_time),
			  ukarch_time_nsec_to_usec(t->exec_time) % 1000000,
			  (t->flags & UK_THREADF_RUNNABLE) ? 'R' : '-',
			  (t->flags & UK_THREADF_EXITED) ? 'D' : '-',
			  (t->flags & UK_THREADF_ECTX) ? 'E' : '-',
			  (t->flags & UK_THREADF_AUXSP) ? 'A' : '-',
			  (t->flags & UK_THREADF_UKTLS) ? 'T' : '-');
	}
}

/* Fallback affinity syscalls. When lib/posix-process is part of the
 * image, sched_affinity.c provides the full Linux semantics, including
 * tid resolution, and these definitions are compiled out.
 */
#if !CONFIG_LIBPOSIX_PROCESS

UK_SYSCALL_R_DEFINE(int, sched_getaffinity, int, pid, long, cpusetsize,
		    unsigned long *, mask)
{
	struct uk_thread *t = uk_thread_current();
	struct uk_cpumask m;
	long rc;

	if (!t)
		return -ESRCH;
	if (pid != 0 && pid != -1)
		return -ENOSYS; /* No tid registry without posix-process */

	uk_sched_thread_getaffinity(t, &m);
	rc = uk_cpumask_to_user(mask, cpusetsize, &m);
	return (int)rc;
}

UK_SYSCALL_R_DEFINE(int, sched_setaffinity, int, pid, long, cpusetsize,
		    unsigned long *, mask)
{
	struct uk_thread *t = uk_thread_current();
	struct uk_cpumask m;
	int rc;

	/* Without posix-process we cannot resolve tids, but we can
	 * still apply the mask to the calling thread instead of
	 * silently dropping it.
	 */
	if (!t)
		return -ESRCH;
	if (pid != 0 && pid != -1)
		return -ENOSYS;

	rc = uk_cpumask_from_user(&m, mask, cpusetsize);
	if (rc)
		return rc;

	return uk_sched_thread_setaffinity(t, &m);
}

#endif /* !CONFIG_LIBPOSIX_PROCESS */

#define MEMBARRIER_SUPPORTED_CMDS                                              \
	(MEMBARRIER_CMD_GLOBAL | MEMBARRIER_CMD_GLOBAL_EXPEDITED |             \
	 MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED |                            \
	 MEMBARRIER_CMD_PRIVATE_EXPEDITED |                                    \
	 MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED |                           \
	 MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE |                          \
	 MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE)

UK_LLSYSCALL_R_DEFINE(int, membarrier, int, cmd, unsigned int, flags,
		      int __unused, cpu_id)
{
	/*
	 * membarrier is intended as an optimized alternative to using
	 * SMP-safe memory barriers in threads that might run in
	 * parallel. In essence, it allows threads in the fast path to
	 * proceed without barriers, while providing a safe option to
	 * trigger a barrier between running threads on demand with the
	 * `membarrier` syscall. Only threads actively executing on
	 * different cores are affected, since sleeping threads are
	 * implicitly already "barriered".
	 *
	 * Without SMP support membarrier is a no-op, since only a
	 * single thread
	 * -- the one calling membarrier -- can run at one time.
	 * With SMP support, membarrier needs to force (a subset of)
	 * cores on the system to execute memory barriers.
	 */
	if (unlikely(flags))
		return -EINVAL;
	switch (cmd) {
	case MEMBARRIER_CMD_QUERY:
		return MEMBARRIER_SUPPORTED_CMDS;
	case MEMBARRIER_CMD_GLOBAL:
	case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
		/* TODO: implement real cross-core barrier when SMP
		 * supported */
		return 0;
	case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
		/* Registrations not supported; no-op */
		return 0;
	default:
		return -EINVAL;
	}
}
