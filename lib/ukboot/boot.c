/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Unikraft bootstrapping
 *
 * Authors: Simon Kuenzer <simon.kuenzer@neclab.eu>
 *
 *
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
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

#include <uk/config.h>
#include <uk/plat/config.h>

#include <stddef.h>
#include <stdio.h>
#include <errno.h>

#include <uk/boot.h>
#ifdef CONFIG_LIBUKPAGING
#include <uk/falloc.h>
#include <uk/paging.h>
#include <uk/pt.h>
#ifdef CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#endif /* CONFIG_LIBUKVMEM */
#endif /* CONFIG_LIBUKPAGING */
/* FIXME: allocators are hard-coded for now */
#if CONFIG_LIBUKBOOT_INITBBUDDY
#include <uk/allocbbuddy.h>
#define uk_alloc_init uk_allocbbuddy_init
/* The default heap is used by every core. Use the locked variant so that
 * concurrent allocation cannot corrupt the allocator. [Ticket d4c2a6bd2a] */
#define uk_alloc_init_default uk_allocbbuddy_init_shared
#elif CONFIG_LIBUKBOOT_INITREGION
#include <uk/allocregion.h>
#define uk_alloc_init uk_allocregion_init
#elif CONFIG_LIBUKBOOT_INITMIMALLOC
#include <uk/mimalloc.h>
#define uk_alloc_init uk_mimalloc_init
#elif CONFIG_LIBUKBOOT_INITTLSF
#include <uk/tlsf.h>
#define uk_alloc_init uk_tlsf_init
#elif CONFIG_LIBUKBOOT_INITTINYALLOC
#include <uk/tinyalloc.h>
#define uk_alloc_init uk_tinyalloc_init
#endif
#ifndef uk_alloc_init_default
#define uk_alloc_init_default uk_alloc_init
#endif
#if CONFIG_LIBMIMALLOC
/* Heap-init split: general-purpose mimalloc heap layered on top of the
 * early heap. [Ticket 26eb5c4d50] */
#include <uk/mimalloc.h>
#endif /* CONFIG_LIBMIMALLOC */
#if CONFIG_LIBUKBOOT_ALLOCSTACK
#include <uk/allocstack.h>
#if CONFIG_LIBUKBOOT_ALLOCSTACK_PREMAP_ORDER
#define ALLOCSTACK_INITIAL_SIZE				\
	(UK_PAGING_PAGE_SIZE * (1 << CONFIG_LIBUKBOOT_ALLOCSTACK_PREMAP_ORDER))
#endif /* CONFIG_LIBUKBOOT_ALLOCSTACK_PREMAP_ORDER */
#endif /* CONFIG_LIBUKBOOT_ALLOCSTACK */
#if CONFIG_LIBUKSCHED
#include <uk/sched.h>
#endif /* CONFIG_LIBUKSCHED */
#if CONFIG_LIBUKBOOT_INITSCHEDCOOP
#include <uk/schedcoop.h>
#endif /* CONFIG_LIBUKBOOT_INITSCHEDCOOP */
#include <uk/lcpu.h>
#include <uk/pm.h>
#include <uk/plat/memory.h>
#include <uk/plat/time.h>
#include <uk/essentials.h>
#include <uk/arch.h>
#include <uk/print.h>
#include <uk/ctors.h>
#include <uk/init.h>
#ifdef CONFIG_LIBUKSP
#include <uk/sp.h>
#endif
#include <uk/arch/tls.h>
#if CONFIG_LIBUKBOOT_MAINTHREAD
#include "shutdown_req.h"
#endif /* CONFIG_LIBUKBOOT_MAINTHREAD */
#include <uk/errptr.h>
#include "banner.h"

#if CONFIG_LIBUKINTCTLR
#include <uk/intctlr.h>
#endif /* CONFIG_LIBUKINTCTLR */

#if CONFIG_LIBUKBOOT_PERCORE_HEAP
#include <uk/pal/page.h>
#endif /* CONFIG_LIBUKBOOT_PERCORE_HEAP */

#include "init.h"

extern char **boot_argv;
extern int boot_argc;

int main(int argc, char *argv[]) __weak;

typedef void (*_preinit_func_t)(void);
typedef void (*_init_func_t)(int, char**);

/*
 * Function pointer arrays of constructors; provided by
 * the platform's linker script
 */
extern const _preinit_func_t __preinit_array_start[];
extern const _preinit_func_t __preinit_array_end;
extern const _init_func_t __init_array_start[];
extern const _init_func_t __init_array_end;

/* Iterate over one of the arrays above, from ${array_name}_start[]
 * until the end at ${array_name}_end
 */
#define _init_array_foreach(item, array_name)	\
	for ((item) = array_name##_start;	\
	     (item) < &(array_name##_end);	\
	     (item)++)

#if CONFIG_LIBUKBOOT_MAINTHREAD
static __noreturn void main_thread(void *, void *);
static void main_thread_dtor(struct uk_thread *m);
struct uk_semaphore main_sema;
#endif /* CONFIG_LIBUKBOOT_MAINTHREAD */

#if defined(CONFIG_LIBUKBOOT_HEAP_BASE) && defined(CONFIG_LIBUKVMEM)
static struct uk_vas kernel_vas;
#endif /* CONFIG_LIBUKBOOT_HEAP_BASE && CONFIG_LIBUKVMEM */

#if CONFIG_LIBUKBOOT_PERCORE_HEAP

/*
 * Partition of the boot heap reserved for one non-boot core.
 * Partition i is the region for core i + 1. Core 0 keeps the
 * remaining (default) region.
 */
struct percore_heap_part {
	__uptr base;
	__sz len;
};

static struct percore_heap_part percore_heap_parts
	[CONFIG_UKPLAT_CPU_MAXCOUNT > 1 ?
	 CONFIG_UKPLAT_CPU_MAXCOUNT - 1 : 1];

static unsigned int percore_heap_count;

/* A per-core partition smaller than this size is not useful. */
#define UK_PERCORE_HEAP_MIN_SIZE	(16UL << 20)

#if CONFIG_LIBUKACPI && CONFIG_ARCH_X86_64 &&				\
	CONFIG_LIBUKACPI_MADT_FILL_CPU_IDMAP
#include <uk/acpi/madt.h>
#endif

/*
 * Number of cores to carve partitions for. The MADT fill entry runs
 * from the early boot table, before heap_init(). So the ACPI CPU
 * count is known here on x86_64. Fall back to the configured maximum
 * count when ACPI is not available. [Ticket 9a037affad]
 */
static unsigned int percore_heap_ncores(void)
{
	unsigned int n = CONFIG_UKPLAT_CPU_MAXCOUNT;

#if CONFIG_LIBUKACPI && CONFIG_ARCH_X86_64 &&				\
	CONFIG_LIBUKACPI_MADT_FILL_CPU_IDMAP
	if (uk_acpi_present_cpu_count > 0 &&
	    uk_acpi_present_cpu_count < n)
		n = uk_acpi_present_cpu_count;
#endif
	return n;
}

/*
 * Carve one partition from the largest free memory region for each
 * non-boot core. This function must run before uk_alloc_init() in
 * heap_init(), since the default allocator takes ownership of the
 * remaining free regions afterwards. Only the non-paging heap path
 * consumes free regions that way; the paging path uses
 * percore_heap_init_paging() below. [Ticket d826397430]
 */
#ifndef CONFIG_LIBUKBOOT_HEAP_BASE
static void percore_heap_init(void)
{
	struct ukplat_memregion_desc *md;
	struct ukplat_memregion_desc *biggest = NULL;
	unsigned int ncores = percore_heap_ncores();
	unsigned int i;
	__sz part;

	if (ncores < 2)
		return;

	ukplat_memregion_foreach(&md, UKPLAT_MEMRT_FREE, 0, 0) {
		if (!biggest || md->len > biggest->len)
			biggest = md;
	}

	if (!biggest) {
		uk_pr_info("ukboot: per-core heap: no free region found\n");
		return;
	}

	part = UK_PAL_PAGE_ALIGN_DOWN(biggest->len / ncores);
	if (part < UK_PERCORE_HEAP_MIN_SIZE) {
		uk_pr_info("ukboot: per-core heap disabled: "
			  "partition size %lu too small\n",
			(unsigned long)part);
		return;
	}

	for (i = 1; i < ncores; i++) {
		void *base;

		base = ukplat_memregion_alloc(part, UKPLAT_MEMRT_RESERVED,
						UKPLAT_MEMRF_READ |
						UKPLAT_MEMRF_WRITE);
		if (!base)
			break;

		percore_heap_parts[i - 1].base = (__uptr)base;
		percore_heap_parts[i - 1].len = part;
		percore_heap_count = i;

		uk_pr_info("ukboot: per-core heap: partition %u "
			  "%p+%lu for core %u\n",
			(unsigned int)(i - 1), (void *)base,
			(unsigned long)part, (unsigned int)i);
	}

	if (i < ncores) {
		/*
		 * Allocation failed before carving partitions for all
		 * non-boot cores. Unwind partial carve and return the
		 * reserved memory to the default heap. [Ticket b1326f22d2]
		 */
		struct ukplat_bootinfo *bi = ukplat_bootinfo_get();
		unsigned int j;
		int r;

		uk_pr_warn("ukboot: per-core heap: carve failed for core %u of %u; unwinding\n",
			   i, ncores);

		for (j = 0; j < i - 1; j++) {
			__uptr pbase = percore_heap_parts[j].base;
			struct ukplat_memregion_desc *mrd;

			for (r = 0; r < ukplat_memregion_count(); r++) {
				if (ukplat_memregion_get(r, &mrd) == 0 &&
				    mrd->pbase == pbase &&
				    mrd->type == UKPLAT_MEMRT_RESERVED) {
					mrd->type = UKPLAT_MEMRT_FREE;
					mrd->flags = UKPLAT_MEMRF_READ |
						     UKPLAT_MEMRF_WRITE;
					break;
				}
			}
			percore_heap_parts[j].base = 0;
			percore_heap_parts[j].len = 0;
		}
		percore_heap_count = 0;
		if (bi)
			ukplat_memregion_list_coalesce(&bi->mrds);
	}

	if (percore_heap_count) {
		uk_pr_info("ukboot: per-core heap: %u partition(s) "
			  "of %lu bytes for %u core(s); "
			  "core 0 keeps the default region\n",
			(unsigned int)percore_heap_count,
			(unsigned long)part, ncores);
	} else {
		uk_pr_info("ukboot: per-core heap: no partition carved\n");
	}
}
#endif /* !CONFIG_LIBUKBOOT_HEAP_BASE */

#ifdef CONFIG_LIBUKBOOT_HEAP_BASE
/*
 * Paging variant of the per-core carve. With CONFIG_LIBUKBOOT_HEAP_BASE
 * the frame allocator already owns every free page, so the memregion
 * carve above would double-allocate: ukplat_memregion_alloc() does not
 * remove frames from the frame allocator, and heap_init() below maps
 * the default heap straight out of that allocator. Take the partitions
 * from the frame allocator instead, before heap_init() sizes the
 * default heap from the remaining free frames.
 *
 * The partition frames are reached through the direct map, which
 * uk_paging_init() maps read-write over all physical memory when
 * CONFIG_LIBUKPAGING_DIRECTMAP is set. That symbol is architecture
 * driven (always on for x86_64/arm64); without it the partition
 * addresses could not be used, so report the feature unavailable
 * rather than hand out unmapped ranges. [Ticket d826397430]
 */
static void percore_heap_init_paging(struct uk_pagetable *pt)
{
#if !CONFIG_LIBUKPAGING_DIRECTMAP
	(void)pt;
	uk_pr_info("ukboot: per-core heap: not available without the "
		   "direct map\n");
#else
	unsigned int ncores = percore_heap_ncores();
	__sz part;

	if (ncores < 2)
		return;

	/* Per-core share of the free frames. Frame allocators hand
	 * out single aligned power-of-two blocks (the buddy one up to
	 * CONFIG_LIBUKFALLOCBUDDY_MAX_ALLOC_ORDER), so start from the
	 * largest power of two not exceeding the share and halve on
	 * failure until the partition floor is reached. [Ticket
	 * d826397430]
	 */
	part = pt->fa->free_memory / ncores;
	while (part & (part - 1))
		part &= part - 1;
	part = UK_PAL_PAGE_ALIGN_DOWN(part);
	if (part < UK_PERCORE_HEAP_MIN_SIZE) {
		uk_pr_info("ukboot: per-core heap disabled: "
			  "partition size %lu too small\n",
			(unsigned long)part);
		return;
	}

	for (;;) {
		unsigned int i, taken = 0;

		for (i = 1; i < ncores; i++) {
			__paddr_t paddr = UK_PAGING_PADDR_ANY;
			__vaddr_t vaddr;
			int rc;

			rc = pt->fa->falloc(pt->fa, &paddr,
					    part >> UK_PAGING_PAGE_SHIFT,
					    FALLOC_FLAG_ALIGNED);
			if (unlikely(rc))
				break;

			vaddr = uk_pt_frame_vaddr(paddr);
			percore_heap_parts[i - 1].base = (__uptr)vaddr;
			percore_heap_parts[i - 1].len = part;
			percore_heap_count = taken = i;

			uk_pr_info("ukboot: per-core heap: partition %u "
				  "%p+%lu for core %u\n",
				(unsigned int)(i - 1), (void *)vaddr,
				(unsigned long)part, (unsigned int)i);
		}
		if (taken + 1 == ncores) {
			uk_pr_info("ukboot: per-core heap: %u partition(s) "
				  "of %lu bytes for %u core(s); "
				  "core 0 keeps the default region\n",
				(unsigned int)taken,
				(unsigned long)part, ncores);
			return;
		}

		/* Carve failed part-way through. Return the taken
		 * frames and retry with a half-sized partition, or
		 * give up once that would drop below the floor: the
		 * default heap then gets the whole remainder.
		 * [Ticket d826397430]
		 */
		uk_pr_warn("ukboot: per-core heap: carve failed for core %u of %u; unwinding\n",
			   taken + 1, ncores);
		while (taken > 0) {
			pt->fa->ffree(pt->fa,
				      uk_pt_frame_paddr((__vaddr_t)
					percore_heap_parts[taken - 1].base),
				      part >> UK_PAGING_PAGE_SHIFT);
			percore_heap_parts[taken - 1].base = 0;
			percore_heap_parts[taken - 1].len = 0;
			taken--;
		}
		percore_heap_count = 0;
		if (part < UK_PERCORE_HEAP_MIN_SIZE * 2) {
			uk_pr_info("ukboot: per-core heap: no partition carved\n");
			return;
		}
		part >>= 1;
	}
#endif /* !CONFIG_LIBUKPAGING_DIRECTMAP */
}
#endif /* CONFIG_LIBUKBOOT_HEAP_BASE */

unsigned int uk_percore_heap_count(void)
{
	return percore_heap_count;
}

int uk_percore_heap_get(unsigned int i, __uptr *base, __sz *len)
{
	if (i >= percore_heap_count)
		return -EINVAL;

	*base = percore_heap_parts[i].base;
	*len = percore_heap_parts[i].len;
	return 0;
}

#else /* CONFIG_LIBUKBOOT_PERCORE_HEAP */

unsigned int uk_percore_heap_count(void)
{
	return 0;
}

int uk_percore_heap_get(unsigned int i, __uptr *base, __sz *len)
{
	(void)i;
	(void)base;
	(void)len;
	return -ENOTSUP;
}

#endif /* CONFIG_LIBUKBOOT_PERCORE_HEAP */

#if CONFIG_HAVE_SMP && CONFIG_LIBUKBOOT_INITSECONDARY
#if CONFIG_LIBUKACPI && CONFIG_ARCH_X86_64 &&				\
	CONFIG_LIBUKACPI_MADT_FILL_CPU_IDMAP
#include <uk/acpi/madt.h>
#endif
#include <uk/alloc.h>
#include <uk/atomic.h>
#include <uk/pcpuvar.h>
#include <string.h>

/*
 * Secondary CPU bring-up.
 *
 * Nothing in the platform or boot path used to call uk_lcpu_start(),
 * so schedcoop ran on lcpu 0 only and applications had to start the
 * other cores, per-CPU scheduler instances included, on their own.
 * With the trampoline fixed (EFER, kernel CR3 hand-off, per-AP
 * SYSCALL MSRs: [Ticket f05cbd814a]) the platform can own that boot
 * step. uk_boot_entry() calls secondary_cpus_init() right after the
 * boot CPU has started its own scheduler. For every offline CPU it
 *
 *   - creates and registers a schedcoop instance. uk_schedcoop_create()
 *     registers through uk_sched_init(), and registration changes the
 *     global scheduler list without a lock, so all instances are
 *     created here, on the BSP, before any AP is released,
 *   - allocates a startup stack and faults in every page on the BSP:
 *     paging maps heap pages on demand, and an AP faults on its
 *     startup stack before its entry installs an IDT, which ends in a
 *     triple fault,
 *   - starts the CPU, then waits, bounded, for it to come online.
 *
 * The instances run on the default heap, which is the thread-safe
 * bbuddy. Not on the LIBUKBOOT_PERCORE_HEAP partitions: affinity
 * migration can free thread state on a CPU other than the one that
 * allocated it, and a partition allocator has a single owner and no
 * lock. The partitions stay available for the application's data
 * path. [Ticket 25834da0d9]
 *
 * Each AP entry (uk_secondary_entry) initializes its logical CPU,
 * gives the init context the TLS/auxiliary-stack facilities that
 * uk_boot_entry() gives the BSP context, binds its scheduler with
 * uk_sched_start(), which records the cpu_id binding that the
 * affinity code maps masks onto, and then runs that scheduler
 * forever. It stays idle until a thread is pinned to the CPU.
 */
#define UK_SECONDARY_STACK_SIZE		16384

struct uk_secondary_cpu {
	struct uk_sched *sched;
	struct uk_alloc *a;
};

static struct uk_secondary_cpu
	uk_secondary_cpus[CONFIG_UKPLAT_CPU_MAXCOUNT];

/* Number of present CPUs: the ACPI MADT gives it on x86_64,
 * otherwise the configured maximum. Same rule as the per-core heap
 * carve. [Ticket 9a037affad]
 */
static unsigned int secondary_ncores(void)
{
	unsigned int n = CONFIG_UKPLAT_CPU_MAXCOUNT;

#if CONFIG_LIBUKACPI && CONFIG_ARCH_X86_64 &&				\
	CONFIG_LIBUKACPI_MADT_FILL_CPU_IDMAP
	if (uk_acpi_present_cpu_count > 0 &&
	    uk_acpi_present_cpu_count < n)
		n = uk_acpi_present_cpu_count;
#endif
	return n;
}

static __noreturn void uk_secondary_entry(struct uk_lcpu *this_lcpu)
{
	unsigned int cpu = (unsigned int)
		uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
	struct uk_secondary_cpu *sc;
	struct ukarch_auxspcb *auxspcb;
	struct uk_alloc *a;
	void *tls, *auxstack;
	__uptr uktlsp, auxsp;

	if (unlikely(cpu >= ARRAY_SIZE(uk_secondary_cpus)))
		uk_lcpu_halt();
	sc = &uk_secondary_cpus[cpu];
	if (unlikely(!sc->sched))
		uk_lcpu_halt();

	if (unlikely(uk_lcpu_init(this_lcpu)))
		uk_lcpu_halt();

	/* Give this context the same facilities uk_boot_entry()
	 * gives the BSP context: a UKTLS area and an auxiliary
	 * stack. A posix thread created later on this scheduler
	 * asserts that its creating context carries UKTLS. [Ticket
	 * 25834da0d9]
	 */
	a = sc->a;
	tls = uk_memalign(a, ukarch_tls_area_align(),
			  ukarch_tls_area_size());
	if (unlikely(!tls))
		uk_lcpu_halt();
	ukarch_tls_area_init(tls);
	uktlsp = ukarch_tls_tlsp(tls);
	uk_lcpu_tlsp_set(uktlsp);

	auxstack = uk_memalign(a, UKARCH_AUXSP_ALIGN, AUXSTACK_SIZE);
	if (unlikely(!auxstack))
		uk_lcpu_halt();
	auxsp = ukarch_gen_sp(auxstack, AUXSTACK_SIZE);
	ukarch_auxsp_init(auxsp);
	auxspcb = ukarch_auxsp_get_cb(auxsp);
	if (unlikely(!auxspcb))
		uk_lcpu_halt();
	ukarch_auxspcb_set_uktlsp(auxspcb, uktlsp);
	uk_lcpu_set_auxsp(auxsp);

	/* Bind this context as the init thread of this CPU's
	 * scheduler. uk_sched_start() records the CPU binding that
	 * maps affinity masks onto this scheduler.
	 */
	if (unlikely(uk_sched_start(sc->sched)))
		uk_lcpu_halt();

	/* BUSY0 -> IDLE. This is the state the idle path expects. */
	uk_dec(&this_lcpu->state);

	uk_lcpu_enable_irq();

#if CONFIG_LIBUKBOOT_SECONDARY_IDLE_HALT
	/*
	 * Hand this CPU over to its halting idle thread instead of
	 * busy-yielding here. [Ticket 8d3389743a]
	 *
	 * The bare `while (1) uk_sched_yield()` left this context - the
	 * scheduler's always-runnable "init" thread - as schedule()'s
	 * fallback pick on every pass (the `next = prev` branch), so the
	 * core re-entered the scheduler in a tight loop and its QEMU vCPU
	 * thread burned a full host core even with no work. It also meant
	 * the halting `idle_thread_fn` never ran on a secondary: only the
	 * BSP ever halted (it parks its own init context on the shutdown
	 * semaphore, so its scheduler falls back to the idle thread, which
	 * halts with a bounded poll deadline - the path that drains the
	 * cross-CPU inbox and retries a work steal). Do the same here:
	 * block this init context and yield once. With `prev` blocked and
	 * nothing else runnable, schedule() picks the idle thread, which
	 * halts the core on its bounded deadline; when a real thread lands
	 * here the idle thread yields to it, and when the queues empty it
	 * re-halts. The init context stays blocked (nothing wakes it), so
	 * the core is driven only by real threads plus the halting idle
	 * thread - which is what drops its host CPU usage toward zero on
	 * a quiet CPU. A KVM x86 secondary gets no i8254 tick (the timer
	 * is routed to the boot CPU), so honouring that bounded deadline
	 * needs the per-vCPU LAPIC one-shot wake,
	 * CONFIG_KVM_X86_LAPIC_ONESHOT; without it a halted secondary would
	 * never re-poll its inbox or retry a steal.
	 */
	/*
	 * Loud guard: Kconfig defaults this park to n unless a per-core wake
	 * source exists [Ticket ee5f64f07f]; reaching here with
	 * CONFIG_KVM_X86_LAPIC_ONESHOT off on KVM x86_64 means it was forced
	 * on by hand. The i8254 tick reaches only cpu 0 and
	 * `uk_sched_kick_cpu()` deliberately sends no IPI, so the bounded
	 * idle deadline of this core would never fire again: name the trap
	 * once per secondary on the console instead of stalling silently.
	 * Use uk_pr_err, not uk_pr_warn: the default build level is ERR, so
	 * a WARN would be compiled out entirely (lib/ukprint print.h).
	 */
#if CONFIG_ARCH_X86_64 && CONFIG_PLAT_KVM && !CONFIG_KVM_X86_LAPIC_ONESHOT
	uk_pr_err("ukboot: cpu %u halts on idle (CONFIG_LIBUKBOOT_SECONDARY_IDLE_HALT=y) but has no per-CPU wake source: the i8254 tick reaches only cpu 0 and CONFIG_KVM_X86_LAPIC_ONESHOT is off. This core can stall silently (inbox drains, affinity migrations, sleep expiries and steal retries stop). Set CONFIG_LIBUKBOOT_SECONDARY_IDLE_HALT=n (busy-yield) or CONFIG_KVM_X86_LAPIC_ONESHOT=y.\n",
		  cpu);
#endif /* CONFIG_ARCH_X86_64 && CONFIG_PLAT_KVM && !KVM_X86_LAPIC_ONESHOT */

	while (1) {
		uk_thread_block(uk_thread_current());
		uk_sched_yield();
	}
#else
	while (1)
		uk_sched_yield();
#endif
}

static void secondary_cpus_init(struct uk_alloc *a)
{
	static __u64 idx[CONFIG_UKPLAT_CPU_MAXCOUNT - 1];
	static __uptr sp[CONFIG_UKPLAT_CPU_MAXCOUNT - 1];
	static __uptr entry[CONFIG_UKPLAT_CPU_MAXCOUNT - 1];
	unsigned int ncores = secondary_ncores();
	unsigned int n = 0, started, i, j;
	int rc;

	for (i = 1; i < ncores; i++) {
		struct uk_secondary_cpu *sc = &uk_secondary_cpus[i];
		struct uk_sched *s;
		void *stk;

		if (uk_load_n(&uk_pcpuvar_lval((__u64)i, uk_lcpus).state)
		    != UK_LCPU_STATE_OFFLINE)
			continue;

		stk = uk_malloc(a, UK_SECONDARY_STACK_SIZE);
		if (unlikely(!stk)) {
			uk_pr_warn("ukboot: cpu %u: no startup stack\n", i);
			continue;
		}
		/* Fault in every stack page on the BSP. Paging maps
		 * heap pages on demand. An AP takes the page fault
		 * before it loads an IDT, which ends in a triple
		 * fault. Writing the pages here makes them present
		 * in the page table the AP loads. [Ticket 25834da0d9]
		 */
		memset(stk, 0, UK_SECONDARY_STACK_SIZE);

		/* Create and register this AP's scheduler here, on
		 * the BSP, before the release: registration changes
		 * the global scheduler list without a lock, and the
		 * instance must exist before this CPU can run
		 * threads. [Ticket 25834da0d9]
		 */
		s = uk_schedcoop_create(a, a, a, a);
		if (unlikely(!s)) {
			uk_pr_warn("ukboot: cpu %u: scheduler create failed\n",
				   i);
			uk_free(a, stk);
			continue;
		}

		sc->sched = s;
		sc->a = a;

		idx[n] = i;
		sp[n] = (__uptr)stk + UK_SECONDARY_STACK_SIZE;
		entry[n] = (__uptr)uk_secondary_entry;
		n++;
	}

	if (n == 0) {
		uk_pr_info("ukboot: no secondary CPUs to start\n");
		return;
	}

	started = n;
	rc = uk_lcpu_start(idx, &started, sp, entry, 0);
	if (unlikely(rc))
		uk_pr_warn("ukboot: uk_lcpu_start: %d, %u of %u CPUs released\n",
			   rc, started, n);

	for (j = 0; j < started; j++) {
		struct uk_lcpu *lcpu =
			&uk_pcpuvar_lval(idx[j], uk_lcpus);
		unsigned long spins;
		int online = 0;

		/*
		 * Bounded wait for the AP to come online.
		 * uk_load_n reloads the state on every iteration. A
		 * plain read can be hoisted out of this spin loop by
		 * the compiler. [Ticket 25834da0d9]
		 */
		for (spins = 0; spins < 200000000UL; spins++) {
			if (uk_lcpu_state_is_online(
				    uk_load_n(&lcpu->state))) {
				online = 1;
				break;
			}
#if CONFIG_ARCH_X86_64
			__asm__ __volatile__("pause");
#endif
		}
		if (online)
			uk_pr_info("ukboot: cpu %u online\n",
				   (unsigned int)idx[j]);
		else
			uk_pr_warn("ukboot: cpu %u did not come online\n",
				   (unsigned int)idx[j]);
	}
}
#endif /* CONFIG_HAVE_SMP && CONFIG_LIBUKBOOT_INITSECONDARY */

#ifdef CONFIG_LIBUKVMEM
#define HEAP_INITIAL_PAGES	16
#define HEAP_INITIAL_LEN	(HEAP_INITIAL_PAGES << UK_PAGING_PAGE_SHIFT)
#endif /* CONFIG_LIBUKVMEM */

#if CONFIG_LIBUKBOOT_HEAP_GROW
/* [Ticket 5761806920] On-demand growth of the default heap.
 *
 * ukboot boots the allocator over the eagerly mapped run (half of the
 * free frames by default) and the rest of RAM stays with the frame
 * allocator for demand-backed mappings. Measured on that boundary
 * (this ticket): a static split cannot serve both consumers - giving
 * the frame allocator less than ~7 MiB crashes the first demand
 * mapping, while a heap stuck at half fails kernel-side allocation
 * long before RAM runs out. The grower closes the gap dynamically:
 * when the allocator actually runs out, take one batch of frames from
 * the frame allocator, map it inside the heap VMA span ABOVE the
 * watermark (so the mapping happens before bbuddy touches a byte of
 * it - the [Ticket 8921c68fee] invariant, carried over to the growth
 * path), then hand it to the allocator. A reserve floor keeps a
 * demand-page supply behind: growth is what the heap needs now, never
 * more.
 *
 * Locking (documented on the SMP Lock Order wiki): the hook runs with
 * b->lock dropped (bbuddy_palloc drops it first). The owner word below
 * serializes growers: it is taken before `paging_lock` (inside
 * uk_paging_page_map) and before `b->lock` (inside addmem), and never
 * the reverse, while the ukvmem demand path already orders
 * vas_lock > paging_lock and object allocation orders vas_lock >
 * b->lock - so vas_lock > owner > {paging_lock, b->lock} is acyclic.
 * The owner word doubles as a per-CPU re-entrancy guard: an allocation
 * that misses inside the grower itself (e.g. from an IRQ on the grow
 * CPU) sees its own owner, skips growing, and fails exactly as it
 * would without the hook. Spin-waiting is short: a batch is one
 * bounded mapping pass and scheduling is cooperative, so a grower
 * cannot be preempted mid-batch.
 */
#define HEAP_GROW_BATCH_PAGES	(32768UL) /* 128 MiB, 2 MiB aligned */

static struct uk_pagetable *heap_grow_pt;
static struct uk_falloc *heap_grow_fa; /* the frame allocator */
static __vaddr_t heap_grow_next;	/* first unmapped heap VMA byte */
static __vaddr_t heap_grow_end;		/* end of the heap VMA span */
static unsigned long heap_grow_reserve;	/* frames kept for demand use */
static volatile unsigned int heap_grow_owner; /* 0, else cpu_id + 1 */
static unsigned int heap_grow_warned;

static void heap_grow_setup(struct uk_pagetable *pt, __vaddr_t base,
			    __sz eager_pages, __vaddr_t span_end)
{
	__sz free_pages = pt->fa->free_memory >> UK_PAGING_PAGE_SHIFT;

	heap_grow_pt = pt;
	heap_grow_fa = pt->fa;
	/* Resume above the eagerly mapped run. The eager run ends
	 * 64 KiB off the large-page grid (HEAP_INITIAL_PAGES); the
	 * first batch fills to the next large-page boundary at 4 KiB
	 * granularity so every batch after it is 2 MiB aligned and can
	 * map as large leaves.
	 */
	heap_grow_next = base + (eager_pages << UK_PAGING_PAGE_SHIFT);
	heap_grow_end = span_end;
	heap_grow_reserve = (free_pages / 8) + UK_PAGING_PT_PAGES(free_pages);
	uk_pr_info(
	    "ukboot: heap: on-demand grow armed: batch %lu MiB, frame reserve "
	    "%lu MiB, growable span %lu MiB\n",
	    (unsigned long)((HEAP_GROW_BATCH_PAGES << UK_PAGING_PAGE_SHIFT) >>
			    20),
	    (unsigned long)((heap_grow_reserve << UK_PAGING_PAGE_SHIFT) >> 20),
	    (unsigned long)((heap_grow_end - heap_grow_next) >> 20));
}

/* Map `[va, va+n)` inside the heap span and hand it to the allocator.
 * The mapping completes BEFORE addmem touches a byte: the invariant
 * that made the eager pre-mapping necessary at boot is carried over to
 * every grown chunk, so bbuddy never faults inside its own lock.
 */
static int heap_grow_chunk(struct uk_alloc *a, __vaddr_t va,
			   unsigned long npages)
{
	int rc = uk_paging_page_map(heap_grow_pt, va, UK_PAGING_PADDR_ANY,
				    npages, UK_PAGING_PAGE_ATTR_PROT_RW, 0);
	if (rc)
		return rc;
	rc = uk_alloc_addmem(a, (void *)va,
			     npages << UK_PAGING_PAGE_SHIFT);
	if (rc)
		return rc; /* mapping stands unused; the allocator never saw it */
	heap_grow_next = va + (npages << UK_PAGING_PAGE_SHIFT);
	uk_pr_info("ukboot: heap: grew domain by %lu pages to 0x%lx; %lu MiB frames left\n",
		   npages, (unsigned long)heap_grow_next,
		   (unsigned long)(heap_grow_fa->free_memory >> 20));
	return 0;
}

static int heap_grow(void *ctx, unsigned long num_pages)
{
	struct uk_alloc *a = ctx;
	int cpu = uk_sched_current_cpu();
	unsigned int cpu1;
	unsigned int exp;
	unsigned long free_pages, usable, target, rem, npages;
	__vaddr_t va, start;
	int rc;

	/* An unknown CPU cannot safely claim a per-CPU reentry token. */
	if (cpu < 0)
		return -EAGAIN;
	cpu1 = (unsigned int)cpu + 1;
	for (;;) {
		exp = 0;
		if (uk_compare_exchange_n(&heap_grow_owner, &exp, cpu1))
			break;
		if (exp == cpu1)
			return -EAGAIN; /* grow miss inside the grower */
		uk_arch_spinwait();
	}

	if (heap_grow_next >= heap_grow_end) {
		rc = -ENOSPC;
		goto out;
	}
	free_pages = heap_grow_fa->free_memory >> UK_PAGING_PAGE_SHIFT;
	if (free_pages <= heap_grow_reserve ||
	    free_pages - heap_grow_reserve < 512) {
		rc = -ENOMEM;
		if (!heap_grow_warned) {
			heap_grow_warned = 1;
			uk_pr_warn("ukboot: heap: grow refused, frame reserve "
				   "%lu MiB reached; heap failures below are "
				   "real memory pressure [Ticket 5761806920]\n",
				   (unsigned long)((heap_grow_reserve
						    << UK_PAGING_PAGE_SHIFT) >>
						   20));
		}
		goto out;
	}
	usable = ((free_pages - heap_grow_reserve) / 512) * 512;

	/* Grow enough to cover the failed request - the allocator can
	 * only serve a request from one contiguous free chunk, so
	 * "some" new memory is not enough unless it is "enough" new
	 * memory - with batch slack so a stream of misses does not
	 * enter the grower per request.
	 */
	target = (num_pages + 511UL) & ~511UL;
	if (target < HEAP_GROW_BATCH_PAGES)
		target = HEAP_GROW_BATCH_PAGES;
	if (target > usable)
		target = usable;

	rem = target;
	va = start = heap_grow_next;
	if ((((uintptr_t)va) & (UK_PAGING_PAGE_Lx_SIZE(1) - 1)) != 0 &&
	    rem > 0) {
		/* fill the first partial large-page window at 4 KiB
		 * granularity so every chunk after it is 2 MiB aligned
		 * and can map as large leaves.
		 */
		npages =
		    (UK_PAGING_PAGE_Lx_SIZE(1) -
		     (((uintptr_t)va) & (UK_PAGING_PAGE_Lx_SIZE(1) - 1))) >>
		    UK_PAGING_PAGE_SHIFT;
		if (npages > (heap_grow_end - va) >> UK_PAGING_PAGE_SHIFT)
			npages = (heap_grow_end - va) >> UK_PAGING_PAGE_SHIFT;
		if (npages > rem)
			npages = rem;
		if (npages > 0) {
			rc = heap_grow_chunk(a, va, npages);
			if (rc)
				goto out;
			rem -= npages < rem ? npages : rem;
			va = heap_grow_next;
		}
	}
	if (rem >= 512 && va + (rem << UK_PAGING_PAGE_SHIFT) > heap_grow_end)
		rem = ((heap_grow_end - va) >> UK_PAGING_PAGE_SHIFT) & ~511UL;
	if (rem >= 512) {
		rc = heap_grow_chunk(a, va, rem);
		if (rc)
			goto out;
	}
	rc = heap_grow_next != start ? 0 : -ENOSPC;
out:
	if (rc == -ENOSPC && !heap_grow_warned) {
		heap_grow_warned = 1;
		uk_pr_warn("ukboot: heap: no usable space remains in the "
			   "growth span\n");
	}
	uk_store_n(&heap_grow_owner, 0);
	return rc;
}
#endif /* CONFIG_LIBUKBOOT_HEAP_GROW */

static struct uk_alloc *heap_init()
{
	struct uk_alloc *a = NULL;
#ifdef CONFIG_LIBUKBOOT_HEAP_BASE
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	__sz free_pages, alloc_pages;
	__vaddr_t heap_base;
#ifdef CONFIG_LIBUKVMEM
	__vaddr_t vaddr;
	__sz eager_pages;
#endif /* CONFIG_LIBUKVMEM */
	int rc;
#else /* CONFIG_LIBUKBOOT_HEAP_BASE */
	struct ukplat_memregion_desc *md;
#endif /* !CONFIG_LIBUKBOOT_HEAP_BASE */

#ifdef CONFIG_LIBUKBOOT_HEAP_BASE
	UK_ASSERT(pt);

	#if CONFIG_LIBUKBOOT_PERCORE_HEAP
	/* The default heap below claims the frame allocator's whole
	 * remaining free memory, so carve the per-core partitions first:
	 * taken frames are off the allocator's free count and the heap
	 * sizes itself from what is left. [Ticket d826397430]
	 */
	percore_heap_init_paging(pt);
	#endif /* CONFIG_LIBUKBOOT_PERCORE_HEAP */

	/* Paging is enabled. The available physical memory has already been
	 * added to the frame allocator. No heap area has been mapped. We will
	 * do so at the configured heap base.
	 */
	heap_base = CONFIG_LIBUKBOOT_HEAP_BASE;

#ifdef CONFIG_LIBUKVMEM
	/* In addition to paging, we have virtual address space management. We
	 * will thus also represent the heap as a dedicated VMA to enable
	 * on-demand paging for the heap. However, we have a chicken-egg
	 * problem here. This is because we need an allocator for allocating
	 * VMA objects but to do so, we need to create the heap VMA first.
	 * Theoretically, we could use a simple region allocator to bootstrap.
	 * But then, we would have to cope with VMA objects from different
	 * allocators. So instead, we just initialize a small heap using fixed
	 * mappings and then create the VMA on top. Afterwards, we add the
	 * remainder of the VMA to the allocator.
	 */
	/* [Ticket 8921c68fee] Map half of the free memory eagerly
	 * (largest page size automatically) and cap the heap allocator to
	 * it, instead of only the initial 16 pages. On-demand heap paging
	 * means any first touch of new heap memory faults - including
	 * inside the buddy allocator while it holds its IRQ-masked leaf
	 * lock. The fault handler then waits for the VAS lock, while a
	 * remote VAS critical section allocates and waits for the same
	 * buddy lock: circular wait, and demand faults inside paging
	 * sections mutate state under in-flight operations. The remainder
	 * of the frames stays with the frame allocator for demand-backed
	 * user mappings. With the heap present from boot, kernel-mode
	 * faults - and the cycle - cannot happen.
	 */
	free_pages  = pt->fa->free_memory >> UK_PAGING_PAGE_SHIFT;
	alloc_pages = free_pages - UK_PAGING_PT_PAGES(free_pages);
	eager_pages = (alloc_pages / 2) & ~(__sz)511;
	if (eager_pages < 1024)
		eager_pages = alloc_pages - UK_PAGING_PT_PAGES(alloc_pages);

	rc = uk_paging_page_map(pt, heap_base, UK_PAGING_PADDR_ANY,
				eager_pages + HEAP_INITIAL_PAGES,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0);
	if (unlikely(rc))
		return NULL;

	a = uk_alloc_init_default((void *)heap_base,
				  (eager_pages + HEAP_INITIAL_PAGES) <<
				  UK_PAGING_PAGE_SHIFT);
	if (unlikely(!a))
		return NULL;

	rc = uk_vas_init(&kernel_vas, pt, a);
	if (unlikely(rc))
		return NULL;

	rc = uk_vas_set_active(&kernel_vas);
	if (unlikely(rc))
		return NULL;

	vaddr = heap_base;
	rc = uk_vma_map_anon(&kernel_vas, &vaddr,
			     (alloc_pages + HEAP_INITIAL_PAGES) << UK_PAGING_PAGE_SHIFT,
			     UK_PAGING_PAGE_ATTR_PROT_RW,
			     UK_VMA_MAP_UNINITIALIZED,
			     "heap");
	if (unlikely(rc))
		return NULL;

	/* Reserve platform-mapped device and reserved regions (e.g. LAPIC
	 * MMIO at 0xFEE00000, PCI/BIOS MMIO) in kernel_vas so user-space
	 * hint mmap()s (such as HotSpot compressed-oops heap probes near
	 * 4 GiB) cannot land on top of kernel MMIO mappings and unmap them
	 * on subsequent munmap(). [Ticket f048a9a730]
	 */
	{
		struct ukplat_memregion_desc *rmrd;

		ukplat_memregion_foreach(&rmrd,
					 UKPLAT_MEMRT_RESERVED |
					 UKPLAT_MEMRT_DEVICE,
					 0, 0) {
			__vaddr_t rstart;
			__sz rlen;

			if (!rmrd->pg_count)
				continue;
			rstart = UK_PAGING_PAGE_ALIGN_DOWN(rmrd->vbase);
			rlen = (__sz)rmrd->pg_count
			       << UK_PAGING_PAGE_SHIFT;
			if (rstart == 0) {
				if (rlen <= UK_PAGING_PAGE_SIZE)
					continue;
				rstart = UK_PAGING_PAGE_SIZE;
				rlen -= UK_PAGING_PAGE_SIZE;
			}
			rc = uk_vma_reserve_ex(&kernel_vas, &rstart,
					       rlen, 0, 0, "reserved");
			if (unlikely(rc && rc != -EEXIST))
				uk_pr_warn("ukboot: could not reserve MRD 0x%lx+0x%lx: %d\n",
					   (unsigned long)rstart,
					   (unsigned long)rlen, rc);
		}
	}

	/* [Ticket 178] State the cap installed above so it is never
	 * mistaken for the size of the heap that could exist: the
	 * default allocator owns exactly the eagerly mapped run and
	 * never grows into the frames that remain with the frame
	 * allocator, while the heap VMA spans all of it. Without this
	 * line the gap is silent - heap allocations fail at the domain
	 * end while free frames sit unused.
	 */
	uk_pr_info("ukboot: heap: allocator domain %lu MiB at %p, eagerly mapped in full; heap VMA %lu MiB; %lu MiB of frames left with the frame allocator\n",
		   (unsigned long)(((eager_pages + HEAP_INITIAL_PAGES)
				    << UK_PAGING_PAGE_SHIFT) >> 20),
		   (void *)heap_base,
		   (unsigned long)(((alloc_pages + HEAP_INITIAL_PAGES)
				    << UK_PAGING_PAGE_SHIFT) >> 20),
		   (unsigned long)(pt->fa->free_memory >> 20));

#if CONFIG_LIBUKBOOT_HEAP_GROW
	/* [Ticket 5761806920] Arm on-demand growth into the frames the
	 * frame allocator still holds. Set before any other CPU runs:
	 * the hook fields are read lock-free on the ENOMEM path.
	 */
	heap_grow_setup(pt, heap_base, eager_pages + HEAP_INITIAL_PAGES,
			heap_base + ((alloc_pages + HEAP_INITIAL_PAGES)
				     << UK_PAGING_PAGE_SHIFT));
	if (uk_allocbbuddy_set_grow(a, heap_grow, a))
		uk_pr_warn("ukboot: heap: grow hook refused (not a bbuddy default allocator)\n");
#endif /* CONFIG_LIBUKBOOT_HEAP_GROW */

#else /* CONFIG_LIBUKVMEM */
	free_pages  = pt->fa->free_memory >> UK_PAGING_PAGE_SHIFT;
	alloc_pages = free_pages - UK_PAGING_PT_PAGES(free_pages);

	rc = uk_paging_page_map(pt, heap_base, UK_PAGING_PADDR_ANY,
				alloc_pages, UK_PAGING_PAGE_ATTR_PROT_RW, 0);
	if (unlikely(rc))
		return NULL;

	a = uk_alloc_init_default((void *)heap_base,
				  alloc_pages << UK_PAGING_PAGE_SHIFT);
#endif /* !CONFIG_LIBUKVMEM */
#else /* CONFIG_LIBUKBOOT_HEAP_BASE */
	/* Paging is disabled so we still have the static boot page table set
	 * that maps (some of) the physical memory to virtual memory. The
	 * UKPLAT_MEMRT_FREE memory regions reflect this. Try to use these
	 * memory regions to initialize the allocator. If it fails, we will try
	 * again with the next region. As soon we have an allocator, we simply
	 * add every subsequent region to it.
	 */
#if CONFIG_LIBUKBOOT_PERCORE_HEAP
	/* Reserve one region per non-boot core before the default
	 * allocator claims the remaining free regions.
	 */
	percore_heap_init();
#endif /* CONFIG_LIBUKBOOT_PERCORE_HEAP */

	ukplat_memregion_foreach(&md, UKPLAT_MEMRT_FREE, 0, 0) {
		UK_ASSERT_VALID_FREE_MRD(md);

		uk_pr_debug("Trying %p-%p 0x%02x %s\n",
			    (void *)md->vbase, (void *)(md->vbase + md->len),
			    md->flags,
#if CONFIG_UKPLAT_MEMRNAME
			    md->name
#else /* CONFIG_UKPLAT_MEMRNAME */
			    ""
#endif /* !CONFIG_UKPLAT_MEMRNAME */
			    );

		if (!a)
			a = uk_alloc_init_default((void *)md->vbase, md->len);
		else
			uk_alloc_addmem(a, (void *)md->vbase, md->len);
	}
#endif /* !CONFIG_LIBUKBOOT_HEAP_BASE */

	return a;
}

#if CONFIG_LIBPOSIX_ENVIRON
extern char **environ;
#endif /* CONFIG_LIBPOSIX_ENVIRON */

void uk_boot_entry(void)
{
	struct uk_init_ctx ictx = { 0 };
	struct uk_term_ctx tctx = {
		.exit_code = 0,
		.target = UK_PM_SHUTDOWN_OP_SYSCRASH,
	};
	int rc = 0;
#if CONFIG_LIBUKALLOC
	struct uk_alloc *a = NULL, *sa = NULL, *auxsa = NULL;
#endif
#if CONFIG_LIBUKBOOT_INITALLOC
	struct ukarch_auxspcb *auxspcb;
	__uptr auxsp, uktlsp;
	void *tls = NULL;
	void *auxstack;
#endif
#if CONFIG_LIBUKSCHED
	struct uk_sched *s = NULL;
#endif
#if CONFIG_LIBUKBOOT_MAINTHREAD
	struct uk_thread *m;
#endif /* CONFIG_LIBUKBOOT_MAINTHREAD */
	const uk_ctor_func_t *ctorfn;
	struct uk_inittab_entry *init_entry;

	/* Make sure uk_early_init has been called to process
	 * the cmdline. We should expect at minimum one arg,
	 * CONFIG_UK_NAME.
	 */
	UK_ASSERT(boot_argc);

#if CONFIG_LIBUKBOOT_MAINTHREAD
	/* Initialize main thread semaphore */
	uk_semaphore_init(&main_sema, 0);
	/* Initialize shutdown control structure */
	uk_boot_shutdown_ctl_init();
#endif /* CONFIG_LIBUKBOOT_MAINTHREAD */

	uk_pr_info("Unikraft constructor table at %p - %p\n",
		   &uk_ctortab_start[0], &uk_ctortab_end);
	uk_ctortab_foreach(ctorfn, uk_ctortab_start, uk_ctortab_end) {
		UK_ASSERT(*ctorfn);
		uk_pr_debug("Call constructor: %p())...\n", *ctorfn);
		(*ctorfn)();
	}

#if CONFIG_LIBUKBOOT_INITALLOC
	uk_pr_info("Initialize memory allocator...\n");

	a = heap_init();
	if (unlikely(!a))
		UK_CRASH("Failed to initialize memory allocator\n");
	else {
		rc = ukplat_memallocator_set(a);
		if (unlikely(rc != 0))
			UK_CRASH("Could not set the platform memory allocator\n");
	}

	sa = uk_allocstack_init(a
#if CONFIG_LIBUKVMEM
				, &kernel_vas, ALLOCSTACK_INITIAL_SIZE
#endif /* CONFIG_LIBUKVMEM */
			       );
	if (unlikely(!sa))
		UK_CRASH("Could not initialize stack allocator\n");

	auxsa = uk_allocstack_init(a
#if CONFIG_LIBUKVMEM
				    /* The auxiliary stack must be always
				     * fully mapped.
				     */
				    , &kernel_vas, AUXSTACK_SIZE
#endif /* CONFIG_LIBUKVMEM */
				   );
	if (unlikely(!auxsa))
		UK_CRASH("Could not initialize auxiliary stack allocator\n");

	/* Allocate a TLS for this execution context */
	tls = uk_memalign(a,
			  ukarch_tls_area_align(),
			  ukarch_tls_area_size());
	if (!tls)
		UK_CRASH("Failed to allocate and initialize TLS\n");

	/* Copy from TLS master template */
	ukarch_tls_area_init(tls);
	/* Activate TLS */
	uktlsp = ukarch_tls_tlsp(tls);
	uk_lcpu_tlsp_set(uktlsp);

	/* Allocate auxiliary stack for this execution context */
	auxstack = uk_memalign(auxsa,
			       UKARCH_AUXSP_ALIGN, AUXSTACK_SIZE);
	if (unlikely(!auxstack))
		UK_CRASH("Failed to allocate the auxiliary stack\n");

	/* Activate auxiliary stack */
	auxsp = ukarch_gen_sp(auxstack, AUXSTACK_SIZE);
	ukarch_auxsp_init(auxsp);
	auxspcb = ukarch_auxsp_get_cb(auxsp);
	UK_ASSERT(auxspcb);
	ukarch_auxspcb_set_uktlsp(auxspcb, uktlsp);
	uk_lcpu_set_auxsp(auxsp);
#endif /* CONFIG_LIBUKBOOT_INITALLOC */

#if CONFIG_LIBUKINTCTLR
	uk_pr_info("Initialize the IRQ subsystem...\n");
	rc = uk_intctlr_init(a);
	if (unlikely(rc))
		UK_CRASH("Could not initialize the IRQ subsystem\n");
#endif /* CONFIG_LIBUKINTCTLR */

	/* On most platforms the timer depend on an initialized IRQ subsystem */
	uk_pr_info("Initialize platform time...\n");
	ukplat_time_init();

#if CONFIG_LIBMIMALLOC
	/* Heap-init split [Ticket 26eb5c4d50]: the early heap (bbuddy)
	 * served every boot allocation so far and keeps owning the
	 * page interface, ISR traffic and ukvmem metadata. Now that
	 * TLS is active and the clock runs, layer mimalloc on top of
	 * it and make mimalloc the default uk_alloc: threads, POSIX
	 * and application paths switch to per-thread heaps, while ISRs
	 * must keep allocating from the early heap directly. Failure
	 * is not fatal: the early heap stays the default then. */
	if (uk_mimalloc_switch_default(a) != 0)
		uk_pr_warn("ukboot: mimalloc: falling back to the early heap\n");
#endif /* CONFIG_LIBMIMALLOC */

#if CONFIG_LIBUKBOOT_INITSCHED
	uk_pr_info("Initialize scheduling...\n");
#if CONFIG_LIBUKBOOT_INITSCHEDCOOP
	s = uk_schedcoop_create(a, sa, auxsa, a);
#endif
	if (unlikely(!s))
		UK_CRASH("Failed to initialize scheduling\n");
	uk_sched_start(s);

#if CONFIG_HAVE_SMP && CONFIG_LIBUKBOOT_INITSECONDARY
	/* Secondary CPUs next. Their schedulers only need the
	 * scheduler core up; application threads reach them through
	 * the affinity code once main runs.
	 */
	uk_pr_info("Bringing up secondary CPUs...\n");
	secondary_cpus_init(a);
#endif /* CONFIG_HAVE_SMP && CONFIG_LIBUKBOOT_INITSECONDARY */
#endif /* CONFIG_LIBUKBOOT_INITSCHED */

	ictx.cmdline.argc = boot_argc;
	ictx.cmdline.argv = boot_argv;

#if CONFIG_LIBUKBOOT_MAINTHREAD
	/* Start main thread (will block on semaphore) */
	m = uk_sched_thread_create_fn2(s, main_thread,
				       &ictx, &tctx,
				       0x0 /* default stack size */,
				       0x0 /* default auxiliary stack size */,
				       false, false,
				       "main", NULL,
				       main_thread_dtor);
	if (unlikely(!m || PTRISERR(m)))
		UK_CRASH("Failed to launch application's main()\n");

	/* The main thread stays UK_THREAD_POSIX_NONE: the elfloader
	 * builds the application's process context on it after thread
	 * init, so work stealing must never hand it to another
	 * scheduler. [Ticket 8921c68fee]
	 */

	ictx.tmain = m;
#endif /* CONFIG_LIBUKBOOT_MAINTHREAD */

	/* Enable interrupts before starting the application */
	uk_lcpu_enable_irq();

	/**
	 * Run init table
	 */
	uk_pr_info("Init Table @ %p - %p\n",
		   &uk_inittab_start[0], &uk_inittab_end);
	uk_inittab_foreach(init_entry, uk_inittab_start, uk_inittab_end) {
		UK_ASSERT(init_entry);

		if (!init_entry->init)
			continue;

		uk_pr_debug("Call init function: %p(%p)...\n",
			    init_entry->init, &ictx);
		rc = (*init_entry->init)(&ictx);
		if (rc < 0) {
			uk_pr_err("Init function at %p returned error %d\n",
				  init_entry->init, rc);
			goto exit;
		}
	}

#ifdef CONFIG_LIBUKSP
	uk_stack_chk_guard_setup();
#endif

	print_banner(stdout);
	fflush(stdout);

#if !CONFIG_LIBUKBOOT_MAINTHREAD
	tctx.exit_code = do_main(ictx.cmdline.argc, ictx.cmdline.argv);
	tctx.target = UK_PM_SHUTDOWN_OP_SYSHALT;
#else /* CONFIG_LIBUKBOOT_MAINTHREAD */
	/* Unblock main thread (will execute main()) */
	uk_semaphore_up(&main_sema);

	/* Block execution of "init" until we receive the first request.
	 * The exit code will be set by the main thread.
	 */
	tctx.target = uk_boot_shutdown_barrier();
#endif /* CONFIG_LIBUKBOOT_MAINTHREAD */

exit:
	uk_pr_info("Shutting down system (%d)\n", tctx.target);

	/**
	 * Call termination functions from init table in reverse order
	 */
	/* NOTE: The init loop left `init_entry` at the position that is one
	 *       step further after the last successfully initialized  entry
	 */
	init_entry--;
	uk_inittab_foreach_reverse2(init_entry, uk_inittab_start) {
		UK_ASSERT(init_entry);

		if (!init_entry->term)
			continue;

		uk_pr_debug("Call term function: %p(%p)...\n",
			    init_entry->term, &tctx);
		(*init_entry->term)(&tctx);
	}

	uk_pr_debug("Unikraft terminates with exit status %d (target: %d)\n",
		    tctx.exit_code, tctx.target);
	uk_pm_shutdown(tctx.target); /* does not return */
}

int do_main(int argc, char *argv[])
{
	char **envp __maybe_unused;
	const _preinit_func_t *preinit_func;
	const _init_func_t *init_func;
	int ret;

	/*
	 * Application
	 *
	 * We are calling the application constructors right before calling
	 * the application's main(). All of our Unikraft systems, VFS,
	 * networking stack are initialized at this point. This way we closely
	 * mimic what a regular user application (e.g., BSD, Linux) would expect
	 * from its OS being initialized.
	 */
	uk_pr_info("Pre-init table at %p - %p\n",
		   &__preinit_array_start[0], &__preinit_array_end);
	_init_array_foreach(preinit_func, __preinit_array) {
		if (!*preinit_func)
			continue;

		uk_pr_debug("Call pre-init constructor: %p()...\n",
			    *preinit_func);
		(*preinit_func)();
	}

	uk_pr_info("Constructor table at %p - %p\n",
		   &__init_array_start[0], &__init_array_end);
	_init_array_foreach(init_func, __init_array) {
		if (!*init_func)
			continue;

		uk_pr_debug("Call constructor: %p(%d, %p)...\n", *init_func,
			    argc, argv);
		(*init_func)(argc, argv);
	}

#if CONFIG_LIBUKPRINT_KLVL_INFO
#if CONFIG_LIBPOSIX_ENVIRON
	envp = environ;
	if (envp) {
		uk_pr_info("Environment variables:\n");
		while (*envp) {
			uk_pr_info("\t%s\n", *envp);
			envp++;
		}
	}
#endif /* CONFIG_LIBPOSIX_ENVIRON */

	uk_pr_info("Calling main(%d, [", argc);
	for (int i = 0; i < argc; ++i) {
		uk_pr_info("'%s'", argv[i]);
		if ((i + 1) < argc)
			uk_pr_info(", ");
	}
	uk_pr_info("])\n");
#endif /* CONFIG_LIBUKPRINT_KLVL_INFO */

	ret = main(argc, argv);
	uk_pr_info("main returned %d\n", ret);
	return ret;
}

#if CONFIG_LIBUKBOOT_MAINTHREAD
/* Pass ictx so that inittab handlers can update args */
static __noreturn void main_thread(void *a0, void *a1)
{
	struct uk_init_ctx *ictx = (struct uk_init_ctx *)a0;
	struct uk_term_ctx *tctx = (struct uk_term_ctx *)a1;

	UK_ASSERT(ictx);
	UK_ASSERT(tctx);

	/* block until we are allowed to execute main() */
	uk_semaphore_down(&main_sema);
#if CONFIG_LIBUKBOOT_INIT
	tctx->exit_code = do_init(ictx->cmdline.argc, ictx->cmdline.argv);
#else /* !CONFIG_LIBUKBOOT_INIT */
	tctx->exit_code = do_main(ictx->cmdline.argc, ictx->cmdline.argv);
#endif /* !CONFIG_LIBUKBOOT_INIT */

#if !CONFIG_LIBUKBOOT_MAINTHREAD_NOHALT
	/* NOTE: The scheduler's garbage collector would also initiate a
	 *       shutdown request via `main_thread_dtor()`.
	 *       But because of an unknown delay before the GC is called
	 *       we already request a shutdown here in order to go down
	 *       as earlier as possible.
	 */
	uk_boot_shutdown_req(UK_PM_SHUTDOWN_OP_SYSHALT);
#endif /* !LIBUKBOOT_MAINTHREAD_NOHALT */
	/* Terminate "main" thread */
	uk_thread_exit();
}

static void main_thread_dtor(struct uk_thread *m __unused)
{
#if !CONFIG_LIBUKBOOT_MAINTHREAD_NOHALT
	/* NOTE: Here, we request a shutdown as soon as "main" exits.
	 *       It covers also the cases where the "main" thread just exits
	 *       without returning to the caller of `main()` (for example
	 *       via `uk_thread_exit()`).
	 */
	uk_boot_shutdown_req(UK_PM_SHUTDOWN_OP_SYSHALT);
#endif /* !LIBUKBOOT_MAINTHREAD_NOHALT */
}
#endif /* CONFIG_LIBUKBOOT_MAINTHREAD */
