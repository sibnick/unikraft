/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/arch/ctx.h>
#include <uk/essentials.h>
#include <uk/event.h>
#include <uk/plat/config.h>
#include <uk/lcpu.h>
#include <uk/lcpu/ectx.h>
#include <uk/thread.h>
#include <uk/vmem.h>
#include <uk/list.h>

void uk_paging_sd_stats(__u64 *sent, __u64 *rx, __u64 *err, __u64 *gen,
			__u64 *acks, unsigned int n);

#include "signal.h"

void sys_error_handler(struct ukarch_execenv *ee __unused, long arg);

/* Jumps away from exeption context to the actual handler.
 *
 * Notice: isr-safe calls here only
 */
static int sys_error_handler_except(int signum,
				    struct uk_lcpu_except_err_ctx *trap_ctx)
{
	__uptr auxsp, handler_sp, curr_sp;
	__u64 cpu_idx;
	struct sys_error_desc *handler_desc;
	struct ukarch_auxspcb *auxspcb;
	struct ukarch_ctx ctx;
#if CONFIG_LIBUKPLAT_NATIVE_ECTX_ISR_ASSERTIONS
	__sz ectx_align = UK_LCPU_ECTX_ALIGN;
	__u8 ectxbuf[UK_LCPU_ECTX_SIZE + ectx_align];
	struct uk_lcpu_ectx *ectx =
	    (struct uk_lcpu_ectx *)ALIGN_UP((__uptr)ectxbuf, ectx_align);

	uk_lcpu_ectx_init(ectx);
#endif /* CONFIG_LIBUKPLAT_NATIVE_ECTX_ISR_ASSERTIONS */

	UK_ASSERT(trap_ctx);

	cpu_idx = uk_lcpu_get_current_idx_in_except();
	auxsp = uk_pcpuvar_lval(cpu_idx, UK_LCPU_AUXSP_SYM);
	curr_sp =
	    uk_lcpu_regs_get(uk_lcpu_except_err_ctx_get_regs(trap_ctx), SP);

	/* If there is no auxsp, the fault happened during boot before
	 * an aux stack is set up. If, however, we are executing in auxsp
	 * then we know fore sure we are in uk context (not application).
	 */
	if (!auxsp || SP_IN_AUXSP(curr_sp, auxsp))
		return UK_EVENT_NOT_HANDLED;

	/* Prepare execution stack. Use the aux stack, as it's
	 * the stack handle_self() expects to be opreating on.
	 */
	auxspcb = ukarch_auxsp_get_cb(auxsp);
	handler_sp = ukarch_auxspcb_get_curr_fp(auxspcb);
	handler_sp = ALIGN_DOWN(handler_sp - sizeof(*handler_desc),
				UKARCH_EXECENV_END_ALIGN);

	handler_desc = (struct sys_error_desc *)handler_sp;
	handler_desc->signum = signum;
	handler_desc->auxsp = auxsp;
	handler_desc->vaddr = uk_lcpu_except_err_ctx_get_fault_addr(trap_ctx);

	/* DBG VARIANT P: the fatal-frame fault address. Classifies
	 * user faults: NULL-ish (logic bug), kernel-heap-shaped
	 * (stale-translation corruption into recycled frames), or
	 * unmapped-but-plausible (missing mapping).
	 */
	{
		static unsigned int faultdbg_left = 40;

		if (faultdbg_left-- > 0) {
			__u64 acks4[4] = {0, 0, 0, 0};
			__u64 snt = 0, rx = 0, err = 0, gen = 0;

			uk_paging_sd_stats(&snt, &rx, &err, &gen, acks4, 4);
			/* DBG: thread name only. A VMA probe here is not
			 * possible: the fault may come from the mmap path
			 * with vas->lock held and the vma list torn; any
			 * walk (locked or not) deadlocks or double-faults.
			 */
			const char *th_dbg = "?";
			struct uk_thread *me_dbg = uk_thread_current();

			if (me_dbg && me_dbg->name &&
			    (unsigned long)(void *)me_dbg->name > 0x1000UL &&
			    (unsigned long)(void *)me_dbg->name <
				0x40000000000UL)
				th_dbg = me_dbg->name;
			uk_pr_crit(
			    "SIGFAULT cpu%d sig=%d th=%s vaddr=%p rip=%p fs=%p "
			    "sd s=%llu r=%llu e=%llu g=%llu "
			    "a=%llu,%llu,%llu,%llu\n",
			    (int)cpu_idx, signum, th_dbg,
			    (void *)handler_desc->vaddr,
			    (void *)uk_lcpu_regs_get(
				uk_lcpu_except_err_ctx_get_regs(trap_ctx), PC),
			    (void *)uk_lcpu_tlsp_get(), (unsigned long long)snt,
			    (unsigned long long)rx, (unsigned long long)err,
			    (unsigned long long)gen,
			    (unsigned long long)acks4[0],
			    (unsigned long long)acks4[1],
			    (unsigned long long)acks4[2],
			    (unsigned long long)acks4[3]);
			{
				struct uk_lcpu_regs *rg =
				    uk_lcpu_except_err_ctx_get_regs(trap_ctx);

				if (0)
					uk_pr_crit(
					    "SFRG rip=%p rsp=%p rax=%lx "
					    "rbx=%lx rcx=%lx rdx=%lx rsi=%lx "
					    "rdi=%lx rbp=%lx r8=%lx r12=%lx\n",
					    (void *)uk_lcpu_regs_get(rg, RIP),
					    (void *)uk_lcpu_regs_get(rg, RSP),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, RAX),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, RBX),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, RCX),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, RDX),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, RSI),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, RDI),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, RBP),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, R8),
					    (__u64)(unsigned long)
						uk_lcpu_regs_get(rg, R12));
			}
		}
	}

#if CONFIG_LIBUKPLAT_NATIVE_ECTX_ISR_ASSERTIONS
	uk_lcpu_ectx_assert_equal(ectx);
#endif /* CONFIG_LIBUKPLAT_NATIVE_ECTX_ISR_ASSERTIONS */

	/* Jump away from the exception context */
	ukarch_ctx_init_ehtrampo(
	    &ctx,
	    (struct uk_lcpu_regs *)uk_lcpu_except_err_ctx_get_regs(trap_ctx),
	    handler_sp, sys_error_handler, (long)handler_desc);
	ukarch_ctx_jump(&ctx);
	UK_BUG(); /* noreturn */

	return 0;
}

static int pprocess_signal_pf_handler(void *arg)
{
	return sys_error_handler_except(SIGSEGV, arg);
}

static int pprocess_signal_invop_handler(void *arg)
{
	return sys_error_handler_except(SIGILL, arg);
}

static int pprocess_signal_dbg_handler(void *arg)
{
	return sys_error_handler_except(SIGTRAP, arg);
}

static int pprocess_signal_bus_handler(void *arg)
{
	return sys_error_handler_except(SIGBUS, arg);
}

static int pprocess_signal_math_handler(void *arg)
{
	return sys_error_handler_except(SIGFPE, arg);
}

/* Execute system fault handlers last, as:
 * 1. We want to give other kernel components the chance to handle the error
 *    first (page faults, fpu emulation, gdb stub).
 * 2. We cannot return from the isr-safe context if we can't handle the signal.
 */
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_ERR_PAGE_FAULT,
		      pprocess_signal_pf_handler, UK_PRIO_LATEST);
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_ERR_INVALID_OP,
		      pprocess_signal_invop_handler, UK_PRIO_LATEST);
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_DEBUG, pprocess_signal_dbg_handler,
		      UK_PRIO_LATEST);
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_ERR_BUS_ERROR,
		      pprocess_signal_bus_handler, UK_PRIO_LATEST);
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_ERR_MATH,
		      pprocess_signal_math_handler, UK_PRIO_LATEST);
