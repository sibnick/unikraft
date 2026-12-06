/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Simple memory pool using LIFO principle
 *
 * Authors: Simon Kuenzer <simon.kuenzer@neclab.eu>
 *          Marc Rittinghaus <marc.rittinghaus@kit.edu>
 *
 *
 * Copyright (c) 2020, NEC Laboratories Europe GmbH, NEC Corporation,
 *                     All rights reserved.
 *               2022, Karlsruhe Institute of Technology (KIT),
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

#include <uk/essentials.h>
#include <uk/alloc_impl.h>
#include <uk/allocpool.h>
#include <uk/list.h>
#include <string.h>
#include <errno.h>
#if CONFIG_HAVE_SMP
#include <uk/arch.h>
#include <uk/arch/spinlock.h>
#include <uk/lcpu/except.h>
#include <uk/lockstat.h>
#include <uk/pcpuvar.h>
#endif /* CONFIG_HAVE_SMP */

/*
 * POOL: MEMORY LAYOUT
 *
 *          ++---------------------++
 *          || struct uk_allocpool ||
 *          ||                     ||
 *          ++---------------------++
 *          |    // padding //      |
 *          +=======================+
 *          |       OBJECT 1        |
 *          +=======================+
 *          |       OBJECT 2        |
 *          +=======================+
 *          |       OBJECT 3        |
 *          +=======================+
 *          |         ...           |
 *          v                       v
 */

/*
 * SMP USE MODEL: PER-QUEUE (SINGLE-OWNER) POOLS
 *
 * The pool is intended to serve as a per-netdev-queue fixed-size
 * object allocator on SMP. Steady-state object retrieval and same-CPU
 * return are plain LIFO list operations and take no locks at all.
 *
 * Contract:
 *   - Objects must only be taken on the CPU that owns the pool (the
 *     CPU that created it, or the CPU bound through
 *     uk_allocpool_set_owner()). The main free list and the arena bump
 *     cursor are owner-private and are not protected. With
 *     CONFIG_LIBUKALLOCPOOL_SANITY, retrieval on a foreign CPU is
 *     caught by an assert instead of silently damaging the pool.
 *   - Objects may be returned from any CPU. A return from a foreign
 *     CPU is staged on a lock-protected ingress list (interrupts off
 *     around the lock, following the allocator locking convention) and
 *     is drained into the owner's free list the next time the owner
 *     takes an object. This makes uk_free() on the pool's uk_alloc
 *     interface - e.g. uk_netbuf_free_single() releasing a buffer that
 *     an RX queue on another CPU allocated - correct without the owner
 *     ever paying for a lock on its fast path.
 *   - The owner path mutates the owner-private bookkeeping (free list,
 *     bump cursor, counters) with interrupts masked off as well, on the
 *     same allocator locking convention: an ISR running on the owner
 *     CPU - e.g. an MSI-X queue interrupt with driver-affinity after
 *     ENA 1:1 queue affinity - may return an object and would otherwise
 *     re-enter the unprotected LIFO list on top of an interrupted
 *     take() or return(). [Ticket 4ca1128fb3]
 *   - With CONFIG_LIBUKALLOCPOOL_SANITY, returning an object that does
 *     not belong to the pool's arena is asserted instead of corrupting
 *     the receiving pool's free lists.
 *   - uk_allocpool_set_owner() and uk_allocpool_free() require a
 *     quiescent pool: no operation in flight on any CPU while they
 *     run (kernel-doc in uk/allocpool.h). [Ticket 4ca1128fb3]
 *
 * TODO(684061b6f5): replace the ingress spinlock handoff with the
 * lock-free per-CPU SPSC ring once `uk_xcpu` lands.
 * [Ticket 30f5e4b2de]
 */

#define MIN_OBJ_ALIGN sizeof(void *)
#define MIN_OBJ_LEN sizeof(struct uk_list_head)

struct uk_allocpool {
	struct uk_alloc self;

	struct uk_list_head free_obj;
	unsigned int free_obj_count;
	unsigned int obj_count;

	__sz obj_align;
	__sz obj_len;

	struct uk_alloc *parent;
	void *base;

	void *free_pool_pos;

#if CONFIG_HAVE_SMP
	/* Owner CPU index (single-owner discipline, see above). The
	 * creating CPU owns the pool by default.
	 */
	unsigned int owner_id;

	/* Ingress list for cross-CPU object returns: foreign CPUs
	 * enqueue here under xcpu_lock (IRQs off); only the owner pops
	 * it, so the main free list stays lock-free. Starts on its own
	 * cache line to keep the hot owner fields private.
	 */
	volatile unsigned int xcpu_count __align(UK_ARCH_CACHE_LINE_SIZE);
	struct uk_list_head xcpu_free;
	struct __spinlock xcpu_lock;
#endif /* CONFIG_HAVE_SMP */
};

/* First object slot of the arena: right after the pool header,
 * aligned to the object alignment. This mirrors the obj_ptr
 * computation in uk_allocpool_init(); both must agree. [Ticket 4ca1128fb3]
 */
#define ARENA_START(p)                                                         \
	((void *)ALIGN_UP((__uptr)(p)->base + sizeof(*(p)), (p)->obj_align))

#define POOL_END(p)                                                            \
	((void *)((__uptr)ARENA_START(p) +                                     \
		  (__uptr)(p)->obj_count * (__uptr)(p)->obj_len))

struct free_obj {
	struct uk_list_head list;
};

static inline struct uk_allocpool *ukalloc2pool(struct uk_alloc *a)
{
	UK_ASSERT(a);
	return __containerof(a, struct uk_allocpool, self);
}

#define allocpool2ukalloc(p) (&(p)->self)

struct uk_alloc *uk_allocpool2ukalloc(struct uk_allocpool *p)
{
	UK_ASSERT(p);
	return allocpool2ukalloc(p);
}

static inline void _prepend_free_obj(struct uk_allocpool *p, void *obj)
{
	struct uk_list_head *entry;

	UK_ASSERT(p);
	UK_ASSERT(obj);
	UK_ASSERT(p->free_obj_count < p->obj_count);
	UK_ASSERT(IS_ALIGNED((__sz)obj, p->obj_align));

	entry = &((struct free_obj *)obj)->list;
	uk_list_add(entry, &p->free_obj);
	p->free_obj_count++;
}

#if CONFIG_HAVE_SMP
/* Index of the CPU executing this function. Same source of truth as
 * uk_sched_current_cpu().
 */
static inline unsigned int _pool_current_cpu(void)
{
	return (unsigned int)uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
}
#else  /* !CONFIG_HAVE_SMP */
static inline unsigned int _pool_current_cpu(void)
{
	return 0;
}
#endif /* CONFIG_HAVE_SMP */

/*
 * IRQ masking for the owner-private mutations (free list, bump cursor,
 * counters). On SMP this is the allocator locking convention - the
 * ukallocbbuddy lock runs with interrupts off for exactly this reason:
 * an interrupt handler on the same CPU must not re-enter the allocator
 * bookkeeping on top of an interrupted operation. The owner path needs
 * no cross-CPU lock but must mask just the same. Non-SMP builds keep
 * the pre-existing unmasked owner path (there is no ingress path to be
 * asymmetric with there and single-CPU IRQ-driven pool users are out
 * of this ticket's scope). [Ticket 4ca1128fb3]
 */
#if CONFIG_HAVE_SMP
#define POOL_IRQ_SAVE() uk_lcpu_save_irqf()
#define POOL_IRQ_RESTORE(f) uk_lcpu_restore_irqf(f)
#else /* !CONFIG_HAVE_SMP */
#define POOL_IRQ_SAVE() 0UL
#define POOL_IRQ_RESTORE(f)                                                    \
	do {                                                                   \
		(void)(f);                                                     \
	} while (0)
#endif /* !CONFIG_HAVE_SMP */

/* Ingress-lock acquisition under the IRQ-off spinlock discipline the
 * callers already hold, instrumented with a uklockstat slot when the
 * knob is enabled so tests can count acquisitions per batch. Only the
 * object-staging acquisitions are instrumented; the drain's counter
 * re-check lock is not. [Ticket 4ca1128fb3]
 */
#if CONFIG_HAVE_SMP
#if CONFIG_LIBUKLOCKSTAT
#define POOL_XCPU_LOCK(p)                                                      \
	uk_lockstat_spin_lock(&(p)->xcpu_lock, UK_LS_ALLOCPOOL_XCPU)
#else /* !CONFIG_LIBUKLOCKSTAT */
#define POOL_XCPU_LOCK(p) ukarch_spin_lock(&(p)->xcpu_lock)
#endif /* !CONFIG_LIBUKLOCKSTAT */
#endif /* CONFIG_HAVE_SMP */

/* Number of objects available for retrieval: on the owner's free list
 * or still staged on the cross-CPU ingress list.
 */
static inline unsigned int _pool_avail_count(struct uk_allocpool *p)
{
#if CONFIG_HAVE_SMP
	return p->free_obj_count + p->xcpu_count;
#else  /* !CONFIG_HAVE_SMP */
	return p->free_obj_count;
#endif /* !CONFIG_HAVE_SMP */
}

bool uk_allocpool_obj_in_arena(struct uk_allocpool *p, const void *obj)
{
	__uptr obj_ptr;
	__uptr start;
	__uptr end;

	UK_ASSERT(p);

	obj_ptr = (__uptr)obj;
	start = (__uptr)ARENA_START(p);
	end = (__uptr)POOL_END(p);

	if (unlikely(!obj))
		return false;

	/* Below the first slot: the address points into the pool header
	 * or its padding, not at an object. The previous lower bound
	 * (obj >= base) accepted these. [Ticket 4ca1128fb3]
	 */
	if (obj_ptr < start)
		return false;

	/* Upper bound in subtraction form: obj_ptr is caller-supplied,
	 * so the old sum form (obj_ptr + obj_len > end) could wrap near
	 * UINTPTR_MAX and read as inside the arena. end - start >=
	 * obj_len always (uk_allocpool_init() guarantees obj_count >= 1)
	 * so the subtraction below cannot underflow. [Ticket b244dd1987]
	 */
	if (obj_ptr - start > end - start - p->obj_len)
		return false;

	if (!IS_ALIGNED(obj_ptr, p->obj_align))
		return false;

	/* Slots sit at start + k * obj_len: an address aligned to
	 * obj_align but off the obj_len stride is between two slots and
	 * can never have been handed out. [Ticket 4ca1128fb3]
	 *
	 * obj_len is ALIGN_UP(obj_len, obj_align) and only guaranteed
	 * to be a multiple of obj_align, NOT a power of two (e.g. 1536
	 * with align 8), so the stride test must be a modulo: IS_ALIGNED
	 * is bitwise and only valid on powers of two - it rejected
	 * legitimate slots (0x600 & ~0x5FF == 0x200) and accepted
	 * off-stride ones (32 & ~23 == 32). [Ticket b244dd1987]
	 */
	if ((obj_ptr - start) % p->obj_len != 0)
		return false;

	return true;
}

#if CONFIG_LIBUKALLOCPOOL_SANITY
/* Catch returns of objects that do not belong to this pool's arena
 * (freed into the wrong per-queue pool) early, instead of silently
 * corrupting the receiving pool's free lists. [Ticket 30f5e4b2de]
 * The predicate rejects pool-metadata and off-stride addresses too.
 * [Ticket 4ca1128fb3]
 */
static void _assert_obj_in_arena(struct uk_allocpool *p, void *obj)
{
	UK_ASSERT(uk_allocpool_obj_in_arena(p, obj));
}
#else  /* !CONFIG_LIBUKALLOCPOOL_SANITY */
static inline void _assert_obj_in_arena(struct uk_allocpool *p __maybe_unused,
					void *obj __maybe_unused)
{
}
#endif /* CONFIG_LIBUKALLOCPOOL_SANITY */

#if CONFIG_HAVE_SMP
/* Move objects returned by foreign CPUs onto the owner's free list.
 * Only the owner CPU calls this; the drain is the single place where
 * the owner touches xcpu_lock. Free stats are counted here so the
 * pool's uk_alloc counters stay single-writer (owner CPU only).
 * [Ticket 30f5e4b2de]
 */
static void _xcpu_drain(struct uk_allocpool *p)
{
	struct uk_list_head drained;
	struct uk_list_head *entry, *tmp;
	unsigned int n = 0;
	unsigned long flags;

	UK_ASSERT(_pool_current_cpu() == p->owner_id);

	if (p->xcpu_count == 0)
		return;

	/* Whole drain runs under one mask: it is a batch owner-side
	 * operation (splice under the ingress lock, then LIFO moves)
	 * and the moved objects touch the owner-private free list.
	 * [Ticket 4ca1128fb3]
	 */
	flags = uk_lcpu_save_irqf();
	UK_INIT_LIST_HEAD(&drained);
	POOL_XCPU_LOCK(p);
	if (p->xcpu_count != 0)
		uk_list_splice_init(&p->xcpu_free, &drained);
	ukarch_spin_unlock(&p->xcpu_lock);

	/* Owner-only bookkeeping: the main list is private to this CPU.
	 * Publish before retiring: xcpu_count keeps the batch's number
	 * until every object has been moved onto the free list, so an
	 * observer of _pool_avail_count() never sees the batch sitting
	 * in neither list. The old shape zeroed xcpu_count up front
	 * and transiently undercounted while the move loop ran. The
	 * final subtraction runs under the ingress lock because
	 * foreign CPUs may have staged more objects meanwhile.
	 * [Ticket 4ca1128fb3]
	 */
	uk_list_for_each_safe(entry, tmp, &drained)
	{
		void *obj = uk_list_entry(entry, struct free_obj, list);

		_prepend_free_obj(p, obj);
		uk_alloc_stats_count_free(allocpool2ukalloc(p), obj,
					  p->obj_len);
		n++;
	}
	if (n != 0) {
		ukarch_spin_lock(&p->xcpu_lock);
		p->xcpu_count -= n;
		ukarch_spin_unlock(&p->xcpu_lock);
	}
	uk_lcpu_restore_irqf(flags);
}
#endif /* CONFIG_HAVE_SMP */

/* Route a returned object: same-CPU returns go straight onto the
 * owner's LIFO free list; returns from a foreign CPU are staged on the
 * ingress list and picked up by the owner on its next take(). This
 * makes uk_free() through the pool's uk_alloc interface safe from any
 * CPU while keeping the owner's steady-state path lock-free.
 * [Ticket 30f5e4b2de]
 */
static void _return_obj(struct uk_allocpool *p, void *obj)
{
	UK_ASSERT(p);
	UK_ASSERT(obj);
	_assert_obj_in_arena(p, obj);

#if CONFIG_HAVE_SMP
	if (unlikely(_pool_current_cpu() != p->owner_id)) {
		struct uk_list_head *entry;
		unsigned long flags;

		flags = uk_lcpu_save_irqf();
		POOL_XCPU_LOCK(p);
		entry = &((struct free_obj *)obj)->list;
		uk_list_add(entry, &p->xcpu_free);
		p->xcpu_count++;
		ukarch_spin_unlock(&p->xcpu_lock);
		uk_lcpu_restore_irqf(flags);
		return;
	}
#endif /* CONFIG_HAVE_SMP */

	/* Owner path: mask around the owner-private list mutation so an
	 * ISR on this CPU cannot re-enter the LIFO list mid-return.
	 * [Ticket 4ca1128fb3]
	 */
	{
		unsigned long flags = POOL_IRQ_SAVE();

		_prepend_free_obj(p, obj);

		POOL_IRQ_RESTORE(flags);
	}
	uk_alloc_stats_count_free(allocpool2ukalloc(p), obj, p->obj_len);
}

static inline void *_try_take_free_obj(struct uk_allocpool *p)
{
	struct free_obj *obj;
	unsigned long flags;

	UK_ASSERT(p);

#if CONFIG_HAVE_SMP
#if CONFIG_LIBUKALLOCPOOL_SANITY
	/* Single-owner discipline: only the bound CPU may pop the main
	 * free list or advance the arena bump cursor. Without SANITY,
	 * retrieval on a foreign CPU is undefined, as it always was.
	 */
	UK_ASSERT(_pool_current_cpu() == p->owner_id);
#endif /* CONFIG_LIBUKALLOCPOOL_SANITY */
	if (unlikely(p->xcpu_count != 0))
		_xcpu_drain(p);
#endif /* CONFIG_HAVE_SMP */

	/* The LIFO pop / bump-cursor advance and the counter updates
	 * mutate the same owner-private state the return path does, so
	 * they are masked as well. The drain above runs under its own
	 * mask. [Ticket 4ca1128fb3]
	 */
	flags = POOL_IRQ_SAVE();
	if (uk_list_empty(&p->free_obj)) {
		/* The free list is empty. Check if there is still unused pool
		 * memory that we can use
		 */
		if (unlikely(p->free_obj_count == 0)) {
			POOL_IRQ_RESTORE(flags);
			errno = ENOMEM;
			return NULL;
		}

		obj = p->free_pool_pos;

		UK_ASSERT((__uptr)obj <= (__uptr)POOL_END(p) - p->obj_len);
		p->free_pool_pos = (void *)((__uptr)obj + p->obj_len);
	} else {
		/* We can take an object from the free list */
		obj = uk_list_first_entry(&p->free_obj, struct free_obj, list);
		uk_list_del(&obj->list);
	}

	UK_ASSERT(p->free_obj_count > 0);
	p->free_obj_count--;
	POOL_IRQ_RESTORE(flags);

	UK_ASSERT(IS_ALIGNED((__sz)obj, p->obj_align));
	return (void *)obj;
}

static void pool_free(struct uk_alloc *a, void *ptr)
{
	struct uk_allocpool *p = ukalloc2pool(a);

	if (likely(ptr))
		_return_obj(p, ptr);
}

static void *pool_malloc(struct uk_alloc *a, __sz size __maybe_unused)
{
	struct uk_allocpool *p = ukalloc2pool(a);
	void *obj;

	UK_ASSERT(size <= p->obj_len);

	obj = _try_take_free_obj(p);
	uk_alloc_stats_count_alloc(a, obj, p->obj_len);
	return obj;
}

static int pool_posix_memalign(struct uk_alloc *a, void **memptr,
			       __sz align __maybe_unused,
			       __sz size __maybe_unused)
{
	struct uk_allocpool *p = ukalloc2pool(a);

	UK_ASSERT(size <= p->obj_len);
	UK_ASSERT(p->obj_align % align == 0);

	*memptr = _try_take_free_obj(p);
	uk_alloc_stats_count_alloc(a, *memptr, p->obj_len);
	return (likely(*memptr)) ? 0 : ENOMEM;
}

void *uk_allocpool_take(struct uk_allocpool *p)
{
	void *obj;

	UK_ASSERT(p);

	obj = _try_take_free_obj(p);
	uk_alloc_stats_count_alloc(allocpool2ukalloc(p), obj, p->obj_len);
	return obj;
}

unsigned int uk_allocpool_take_batch(struct uk_allocpool *p, void *obj[],
				     unsigned int count)
{
	unsigned int i;

	UK_ASSERT(p);
	UK_ASSERT(obj);

	for (i = 0; i < count; ++i) {
		obj[i] = _try_take_free_obj(p);
		uk_alloc_stats_count_alloc(allocpool2ukalloc(p), obj[i],
					   p->obj_len);
		if (unlikely(!obj[i]))
			break;
	}

	return i;
}

void uk_allocpool_return(struct uk_allocpool *p, void *obj)
{
	_return_obj(p, obj);
}

void uk_allocpool_return_batch(struct uk_allocpool *p, void *obj[],
			       unsigned int count)
{
	unsigned int i;

	UK_ASSERT(p);
	UK_ASSERT(obj);

#if CONFIG_HAVE_SMP
	if (count > 0 && unlikely(_pool_current_cpu() != p->owner_id)) {
		unsigned long flags;

		/* Stage the whole batch under a single ingress-lock
		 * acquisition instead of locking per object: the
		 * ownership verdict is a property of this CPU, not of
		 * the object, so it cannot differ between the batch's
		 * entries. Sanity-check every object before taking the
		 * lock (the checks are read-only). [Ticket 4ca1128fb3]
		 */
		for (i = 0; i < count; i++)
			_assert_obj_in_arena(p, obj[i]);

		flags = uk_lcpu_save_irqf();
		POOL_XCPU_LOCK(p);
		for (i = 0; i < count; i++)
			uk_list_add(&((struct free_obj *)obj[i])->list,
				    &p->xcpu_free);
		p->xcpu_count += count;
		ukarch_spin_unlock(&p->xcpu_lock);
		uk_lcpu_restore_irqf(flags);
		return;
	}
#endif /* CONFIG_HAVE_SMP */

	for (i = 0; i < count; i++)
		_return_obj(p, obj[i]);
}

static __ssz pool_availmem(struct uk_alloc *a)
{
	struct uk_allocpool *p = ukalloc2pool(a);

	return (__ssz)(_pool_avail_count(p) * p->obj_len);
}

static __ssz pool_maxalloc(struct uk_alloc *a)
{
	struct uk_allocpool *p = ukalloc2pool(a);

	return (__ssz)p->obj_len;
}

__sz uk_allocpool_reqmem(unsigned int obj_count, __sz obj_len, __sz obj_align)
{
	__sz obj_alen;

	UK_ASSERT(POWER_OF_2(obj_align));

	obj_len = MAX(obj_len, MIN_OBJ_LEN);
	obj_align = MAX(obj_align, MIN_OBJ_ALIGN);
	obj_alen = ALIGN_UP(obj_len, obj_align);
	return (sizeof(struct uk_allocpool) + obj_align +
		((__sz)obj_count * obj_alen));
}

unsigned int uk_allocpool_availcount(struct uk_allocpool *p)
{
	return _pool_avail_count(p);
}

unsigned int uk_allocpool_maxcount(struct uk_allocpool *p)
{
	return p->obj_count;
}

__sz uk_allocpool_objlen(struct uk_allocpool *p)
{
	return p->obj_len;
}

struct uk_allocpool *uk_allocpool_init(void *base, __sz len, __sz obj_len,
				       __sz obj_align)
{
	struct uk_allocpool *p;
	struct uk_alloc *a;
	__sz obj_alen;
	__sz left;
	void *obj_ptr;

	UK_ASSERT(POWER_OF_2(obj_align));

	if (unlikely(!base || sizeof(struct uk_allocpool) > len)) {
		errno = ENOSPC;
		return NULL;
	}

	/* apply minimum requirements */
	obj_len = MAX(obj_len, MIN_OBJ_LEN);
	obj_align = MAX(obj_align, MIN_OBJ_ALIGN);

	p = (struct uk_allocpool *)base;
	memset(p, 0, sizeof(*p));
	a = allocpool2ukalloc(p);

	obj_alen = ALIGN_UP(obj_len, obj_align);
	obj_ptr = (void *)ALIGN_UP((__uptr)base + sizeof(*p), obj_align);
	if (unlikely((__uptr)obj_ptr > (__uptr)base + len)) {
		errno = ENOSPC;
		return NULL;
	}

	left = len - ((__uptr)obj_ptr - (__uptr)base);

	p->obj_count = left / obj_alen;
	if (unlikely(p->obj_count == 0)) {
		errno = ENOSPC;
		return NULL;
	}

	p->free_obj_count = p->obj_count;
	UK_INIT_LIST_HEAD(&p->free_obj);

	p->obj_len = obj_alen;
	p->obj_align = obj_align;
	p->base = base;
	p->free_pool_pos = obj_ptr;
	p->parent = NULL;

#if CONFIG_HAVE_SMP
	/* The creating CPU owns the pool by default. Re-bind with
	 * uk_allocpool_set_owner() when the queue is serviced on
	 * another CPU.
	 */
	p->owner_id = _pool_current_cpu();
	p->xcpu_count = 0;
	UK_INIT_LIST_HEAD(&p->xcpu_free);
	ukarch_spin_init(&p->xcpu_lock);
#endif /* CONFIG_HAVE_SMP */

	uk_alloc_init_malloc(a, pool_malloc, uk_calloc_compat,
			     uk_realloc_compat, pool_free, pool_posix_memalign,
			     uk_memalign_compat, pool_maxalloc, pool_availmem,
			     NULL);

	uk_pr_debug("%p: Pool created (%"__PRIsz
		    " B): %u objs of %"__PRIsz
		    " B, aligned to %"__PRIsz
		    " B\n",
		    p, len, p->obj_count, p->obj_len, p->obj_align);
	return p;
}

struct uk_allocpool *uk_allocpool_alloc(struct uk_alloc *parent,
					unsigned int obj_count, __sz obj_len,
					__sz obj_align)
{
	struct uk_allocpool *p;
	void *base;
	__sz len;

	/* uk_allocpool_reqmem computes minimum requirement */
	len = uk_allocpool_reqmem(obj_count, obj_len, obj_align);
	base = uk_malloc(parent, len);
	if (unlikely(!base))
		return NULL;

	p = uk_allocpool_init(base, len, obj_len, obj_align);
	if (unlikely(!p)) {
		uk_free(parent, base);
		return NULL;
	}

	p->parent = parent;
	return p;
}

struct uk_allocpool *uk_allocpool_alloc_aligned(struct uk_alloc *parent,
						unsigned int obj_count,
						__sz obj_len, __sz obj_align,
						__sz arena_align)
{
	struct uk_allocpool *p;
	void *base;
	__sz len;

	UK_ASSERT(parent);
	UK_ASSERT(POWER_OF_2(arena_align));

	/* uk_allocpool_reqmem computes minimum requirement */
	len = uk_allocpool_reqmem(obj_count, obj_len, obj_align);
	/* Back the pool with a single contiguous arena aligned to
	 * arena_align (typically UK_ALLOCPOOL_ARENA_ALIGN_2MB so the
	 * span stays mergeable into huge PTEs once Phase 2.3 huge-page
	 * backing lands). uk_free() on a pointer obtained from
	 * uk_memalign() of the same allocator is the supported pairing
	 * (the same one uk_netbuf_alloc_buf() relies on).
	 * [Ticket 30f5e4b2de]
	 */
	base = uk_memalign(parent, MAX(arena_align, MIN_OBJ_ALIGN), len);
	if (unlikely(!base))
		return NULL;

	p = uk_allocpool_init(base, len, obj_len, obj_align);
	if (unlikely(!p)) {
		uk_free(parent, base);
		return NULL;
	}

	p->parent = parent;
	return p;
}

int uk_allocpool_set_owner(struct uk_allocpool *p, unsigned int cpu)
{
	UK_ASSERT(p);

#if CONFIG_HAVE_SMP
	/* Re-bind the pool to the CPU that will run the queue. Objects
	 * already handed out still return correctly: a return compares
	 * the freeing CPU against the owner value at free time.
	 */
	p->owner_id = cpu;
#else  /* !CONFIG_HAVE_SMP */
	/* Single CPU: CPU 0 always owns every pool */
	(void)cpu;
#endif /* !CONFIG_HAVE_SMP */

	return 0;
}

unsigned int uk_allocpool_owner(struct uk_allocpool *p)
{
	UK_ASSERT(p);

#if CONFIG_HAVE_SMP
	return p->owner_id;
#else  /* !CONFIG_HAVE_SMP */
	return 0;
#endif /* CONFIG_HAVE_SMP */
}

void uk_allocpool_free(struct uk_allocpool *p)
{
	struct uk_alloc *a;
	int rc;

	UK_ASSERT(p);

	/* If we do not have a parent, this pool was created with
	 * uk_allocpool_init(). Such a pool cannot be free'd with
	 * this function since we are not the owner of the allocation
	 */
	UK_ASSERT(p->parent);

#if CONFIG_HAVE_SMP
	/* Bring foreign-CPU returns home before checking. Like take(),
	 * release runs on the owner CPU only (asserted in _xcpu_drain).
	 */
	_xcpu_drain(p);
#endif /* CONFIG_HAVE_SMP */

	/* Make sure we got all objects back */
	UK_ASSERT(p->free_obj_count == p->obj_count);

	/*
	 * uk_alloc_init_malloc() registered the pool's embedded uk_alloc
	 * interface in the lib/ukalloc registry, so the entry must be
	 * removed before the arena (which contains the registry node)
	 * goes away, otherwise the registry keeps a dangling node.
	 * Unregistration can only fail if the pool is somehow the
	 * default allocator; that is a misuse of the pool API, and
	 * leaking the arena is safer than leaving the registry entry
	 * behind. [Ticket 30f5e4b2de]
	 */
	a = allocpool2ukalloc(p);
	rc = uk_alloc_unregister(a);
	if (unlikely(rc != 0)) {
		uk_pr_err("%p: Cannot unregister pool allocator (%d), leaking "
			  "arena\n",
			  p, rc);
		return;
	}

	uk_free(p->parent, p->base);
}
