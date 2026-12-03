/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 */

/*
 * mimalloc uk_alloc frontend [Ticket 26eb5c4d50]
 *
 * Wraps the vendored mimalloc library as a `struct uk_alloc` so the
 * uk_malloc()/POSIX paths keep working unchanged once mimalloc becomes
 * the default heap. The early heap (ukallocbbuddy) stays reachable:
 * page-granular ops (palloc/pfree/addmem) and aligned allocations above
 * the natural alignment forward to it, and it serves the coarse
 * segments mimalloc's prim layer pulls in uk_mimalloc_segment_alloc().
 *
 * Tier tagging: every allocation the frontend's object path hands out
 * carries a 16-byte header holding a magic word, the tier, and the user
 * size. free() classifies by magic, which makes frees safe for both
 * frontend tiers without needing an IRQ-context test (unikraft has
 * none): pointers that never went through the frontend fall back to the
 * mi_is_in_heap_region()/early-heap classification.
 */

#include <errno.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/alloc_impl.h>
#include <uk/arch/limits.h>
#include <uk/arch/types.h>
#include <uk/assert.h>
#include <uk/config.h>
#include <uk/essentials.h>
#include <uk/mimalloc.h>
#include <uk/plat/time.h>
#include <uk/print.h>
#include <uk/thread.h>

#include <mimalloc.h>
#include <mimalloc/internal.h>

#define UK_MI_TIER_EARLY 0
#define UK_MI_TIER_MIMALLOC 1
#define UK_MI_HDR_MAGIC 0xdea110cafe5c4d50ULL /* [Ticket 26eb5c4d50] */
#define UK_MI_HDR_SIZE 16
#define UK_MI_HDR_SIZE_MAX (0x00FFFFFFFFFFFFFFULL)

#if CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY
/* Heap canary in the mimalloc tier, same pattern as the ukalloc
 * ifpages path so one config turns on all allocator diagnostics.
 * [Ticket 26eb5c4d50] */
#define UK_MI_CANARY_BYTES 16
#define UK_MI_CANARY_A 0xdeadbeefcafebabeULL
#define UK_MI_CANARY_B 0x0123456789abcdefULL
#else
#define UK_MI_CANARY_BYTES 0
#endif

struct uk_mi_hdr {
	__u64 magic;
	__u64 meta; /* size << 8 | tier */
};

static struct uk_alloc *mi_back;
static struct uk_alloc mi_fe;

/* Per-thread ids vended from a monotonic counter into each thread's TLS
 * slot; unique per live thread and across TLS area reuse (a new TLS
 * slot always vends a fresh id). Bottom two bits stay zero for
 * mimalloc. [Ticket 26eb5c4d50] */
static __u64 mi_tid_next;

static __uk_tls __u64 mi_tls_id;

unsigned long uk_mimalloc_thread_id(void)
{
	if (unlikely(!mi_tls_id))
		mi_tls_id =
		    __atomic_add_fetch(&mi_tid_next, 4, __ATOMIC_RELAXED);
	return (unsigned long)mi_tls_id;
}

/*
 * Segment-supply instrumentation [Ticket 26eb5c4d50]
 *
 * Observers for the thread-exit heap-growth pre-check: every chunk the
 * prim layer pulls from (or hands back to) the early heap is counted,
 * together with the thread ids the frontend has vended and mimalloc's
 * own view of its live threads. Segment traffic is per-thread, not
 * per-allocation, so the relaxed-atomic counters are off the hot path;
 * the reporting side runs through uk_pr_info and is compiled out
 * unless the INFO log level is enabled.
 */
#define MI_STAT_BIG_PAGES ((__u64)(0x400000 >> __PAGE_SHIFT))

static __u64 mi_stat_alloc_cnt;
static __u64 mi_stat_alloc_big;		/* chunks >= 4 MiB (mimalloc segs) */
static __u64 mi_stat_alloc_pages;
static __u64 mi_stat_free_cnt;
static __u64 mi_stat_free_pages;

void uk_mimalloc_stats(struct uk_mimalloc_stats *st)
{
	if (!st)
		return;
	/* Not a consistent snapshot: fine for growth-curve deltas. */
	st->seg_alloc_cnt =
	    __atomic_load_n(&mi_stat_alloc_cnt, __ATOMIC_RELAXED);
	st->seg_alloc_big =
	    __atomic_load_n(&mi_stat_alloc_big, __ATOMIC_RELAXED);
	st->seg_alloc_pages =
	    __atomic_load_n(&mi_stat_alloc_pages, __ATOMIC_RELAXED);
	st->seg_free_cnt =
	    __atomic_load_n(&mi_stat_free_cnt, __ATOMIC_RELAXED);
	st->seg_free_pages =
	    __atomic_load_n(&mi_stat_free_pages, __ATOMIC_RELAXED);
	st->tid_vended =
	    __atomic_load_n(&mi_tid_next, __ATOMIC_RELAXED) >> 2;
	st->mi_threads = _mi_current_thread_count();
}

/*
 * Segment supply: mimalloc's unikraft prim carves whole power-of-two
 * page chunks from the early heap. The buddy system guarantees every
 * chunk of order o is aligned to o pages, which satisfies any alignment
 * up to the chunk size (segments are 4 MiB).
 */
void *_uk_mimalloc_segment_alloc(__sz size, __sz alignment)
{
	unsigned long num_pages;
	void *p;

	if (unlikely(!mi_back || !size))
		return __NULL;

	num_pages = ALIGN_UP(size, (__sz)__PAGE_SIZE) >> __PAGE_SHIFT;
	p = uk_palloc(mi_back, num_pages);
	if (unlikely(!p))
		return __NULL;

	if (unlikely(alignment > (__sz)__PAGE_SIZE &&
		     ((__uptr)p & (alignment - 1)) != 0)) {
		/* Buddy chunks are order-aligned: cannot happen unless
		 * the early heap violates its contract. Hand back. */
		uk_pr_err("mimalloc: segment %p below alignment %" __PRIuptr
			  "\n",
			  p, alignment);
		uk_pfree(mi_back, p, num_pages);
		return __NULL;
	}
	__atomic_add_fetch(&mi_stat_alloc_cnt, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&mi_stat_alloc_pages, num_pages,
			   __ATOMIC_RELAXED);
	if (num_pages >= MI_STAT_BIG_PAGES)
		__atomic_add_fetch(&mi_stat_alloc_big, 1, __ATOMIC_RELAXED);
	return p;
}

void _uk_mimalloc_segment_free(void *ptr, __sz size)
{
	unsigned long num_pages;

	if (!ptr || !mi_back)
		return;
	num_pages = ALIGN_UP(size, (__sz)__PAGE_SIZE) >> __PAGE_SHIFT;
	uk_pfree(mi_back, ptr, num_pages);
	__atomic_add_fetch(&mi_stat_free_cnt, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&mi_stat_free_pages, num_pages, __ATOMIC_RELAXED);
}

/*
 * Deferred frees from interrupt context [Ticket 26eb5c4d50]
 *
 * uk_mimalloc_isr_free() cannot call mi_free() (the interrupted thread
 * may be mid-heap-operation on this core). mimalloc-tier pointers are
 * pushed onto a lock-free slot stack; the next frontend operation in
 * thread context drains it. This is the seed for the Phase 1.4
 * remote-free ring integration.
 */
#define UK_MI_ISR_RING_SZ 256

static void *mi_isr_ring[UK_MI_ISR_RING_SZ];
static __u64 mi_isr_next;
/* Total pushes/drains: lets the frontend skip the scan entirely when
 * nothing is pending (hot path). [Ticket 26eb5c4d50] */
static __u64 mi_isr_pushed;
static __u64 mi_isr_consumed;

static void uk_mi_isr_push(void *raw)
{
	__u64 i = __atomic_fetch_add(&mi_isr_next, 1, __ATOMIC_RELAXED) %
		  UK_MI_ISR_RING_SZ;
	void *exp = __NULL;

	if (__atomic_compare_exchange_n(&mi_isr_ring[i], &exp, raw, 0,
					__ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
		__atomic_add_fetch(&mi_isr_pushed, 1, __ATOMIC_RELAXED);
		return;
	}
	uk_pr_warn("mimalloc: ISR deferred-free ring full, leaking %p\n", raw);
}

static void uk_mi_isr_drain(void)
{
	void *p;
	unsigned int i;

	if (__atomic_load_n(&mi_isr_pushed, __ATOMIC_RELAXED) ==
	    __atomic_load_n(&mi_isr_consumed, __ATOMIC_RELAXED))
		return;

	for (i = 0; i < UK_MI_ISR_RING_SZ; i++) {
		p = __atomic_exchange_n(&mi_isr_ring[i], __NULL,
					__ATOMIC_ACQUIRE);
		if (p) {
			mi_free(p);
			__atomic_add_fetch(&mi_isr_consumed, 1,
					   __ATOMIC_RELAXED);
		}
	}
}

/* ------------------------------------------------------------------ */

static inline void uk_mi_canary_set(void *user, __sz size)
{
#if CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY
	__u64 *canary = (__u64 *)((char *)user + size);

	canary[0] = UK_MI_CANARY_A;
	canary[1] = UK_MI_CANARY_B;
#else
	(void)user;
	(void)size;
#endif
}

static inline void uk_mi_canary_check(void *user, __sz size)
{
#if CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY
	__u64 *canary = (__u64 *)((char *)user + size);

	if (canary[0] != UK_MI_CANARY_A || canary[1] != UK_MI_CANARY_B)
		uk_pr_err("mimalloc canary: heap overrun ptr=%p size=%" __PRIsz
			  "\n",
			  user, size);
#else
	(void)user;
	(void)size;
#endif
}

static void *uk_mi_tag(void *raw, __sz size, unsigned int tier)
{
	struct uk_mi_hdr *hdr = raw;

	hdr->magic = UK_MI_HDR_MAGIC;
	hdr->meta = ((__u64)size << 8) | tier;
	return (char *)raw + UK_MI_HDR_SIZE;
}

static int uk_mi_untag(const void *user, __sz *size, unsigned int *tier)
{
	const struct uk_mi_hdr *hdr =
	    (const struct uk_mi_hdr *)((const char *)user - UK_MI_HDR_SIZE);

	if (hdr->magic != UK_MI_HDR_MAGIC)
		return -1;
	*size = (__sz)(hdr->meta >> 8);
	*tier = (unsigned int)(hdr->meta & 0xFFU);
	return 0;
}

static inline void *uk_mi_raw(void *user)
{
	return (char *)user - UK_MI_HDR_SIZE;
}

static void *mi_fe_malloc(struct uk_alloc *a, __sz size)
{
	void *raw, *user;

	uk_mi_isr_drain();

	if (!size || size > UK_MI_HDR_SIZE_MAX) {
		errno = ENOMEM;
		return __NULL;
	}

	raw = mi_malloc_aligned(size + UK_MI_HDR_SIZE + UK_MI_CANARY_BYTES, 16);
	if (unlikely(!raw)) {
		errno = ENOMEM;
		return __NULL;
	}

	uk_alloc_stats_count_alloc(a, raw, size);
	user = uk_mi_tag(raw, size, UK_MI_TIER_MIMALLOC);
	uk_mi_canary_set(user, size);
	return user;
}

static void mi_fe_free(struct uk_alloc *a, void *ptr)
{
	__sz size;
	unsigned int tier;

	if (!ptr)
		return;

	if (uk_mi_untag(ptr, &size, &tier) == 0) {
		void *raw = uk_mi_raw(ptr);

		uk_mi_canary_check(ptr, size);
		uk_alloc_stats_count_free(a, raw, size);
		UK_ASSERT(tier == UK_MI_TIER_MIMALLOC);
		mi_free(raw);
		return;
	}

	/* Not from the frontend object path: either a direct mi_* API
	 * pointer or an early-heap pointer (aligned allocations above
	 * the natural alignment are served by the early heap and are
	 * untagged). [Ticket 26eb5c4d50] */
	if (mi_is_in_heap_region(ptr)) {
		uk_alloc_stats_count_free(a, ptr, 0);
		mi_free(ptr);
	} else {
		UK_ASSERT(mi_back);
		mi_back->free(mi_back, ptr);
	}
}

static void *mi_fe_calloc(struct uk_alloc *a, __sz nmemb, __sz size)
{
	void *ptr;
	__sz tlen = nmemb * size;

	if (!tlen || (nmemb > (~(__sz)0) / size))
		return __NULL;

	ptr = mi_fe_malloc(a, tlen);
	if (!ptr)
		return __NULL;

	memset(ptr, 0, tlen);
	return ptr;
}

static void *mi_fe_realloc(struct uk_alloc *a, void *ptr, __sz size)
{
	void *retptr;
	__sz copy_size, oldsize;
	unsigned int tier;

	if (!ptr)
		return mi_fe_malloc(a, size);
	if (!size) {
		mi_fe_free(a, ptr);
		return __NULL;
	}

	if (uk_mi_untag(ptr, &oldsize, &tier) == 0) {
		copy_size = MIN(oldsize, size);
	} else if (mi_is_in_heap_region(ptr)) {
		copy_size = MIN(mi_usable_size(ptr), size);
	} else {
		/* Early-heap pointer: the early heap's own realloc has
		 * the page metadata to copy correctly; full delegation. */
		UK_ASSERT(mi_back);
		return mi_back->realloc(mi_back, ptr, size);
	}

	retptr = mi_fe_malloc(a, size);
	if (!retptr)
		return __NULL;

	memcpy(retptr, ptr, copy_size);
	mi_fe_free(a, ptr);
	return retptr;
}

static int mi_fe_posix_memalign(struct uk_alloc *a, void **memptr, __sz align,
				__sz size)
{
	/* Validations mirror uk_posix_memalign_ifpages() so callers
	 * cannot tell the tiers apart. [Ticket 26eb5c4d50] */
	if (((align - 1) & align) != 0 || (align % sizeof(void *)) != 0)
		return EINVAL;
	if (!size)
		return EINVAL;

	if (align <= 16) {
		void *p = mi_fe_malloc(a, size);

		if (!p)
			return ENOMEM;
		*memptr = p; /* mi_malloc_aligned(16) >= align */
		return 0;
	}

	/* Above-natural alignment: serve from the early heap (page
	 * granularity), exactly as today with bbuddy as default. */
	UK_ASSERT(mi_back);
	return mi_back->posix_memalign(mi_back, memptr, align, size);
}

static void *mi_fe_memalign(struct uk_alloc *a, __sz align, __sz size)
{
	void *ptr;

	if (mi_fe_posix_memalign(a, &ptr, align, size) != 0)
		return __NULL;
	return ptr;
}

/* Page interface: straight to the early heap [Ticket 26eb5c4d50] */

static void *mi_fe_palloc(struct uk_alloc *a, unsigned long num_pages)
{
	UK_ASSERT(mi_back && mi_back->palloc);
	return mi_back->palloc(mi_back, num_pages);
}

static void mi_fe_pfree(struct uk_alloc *a, void *ptr, unsigned long num_pages)
{
	UK_ASSERT(mi_back && mi_back->pfree);
	mi_back->pfree(mi_back, ptr, num_pages);
}

static long mi_fe_pmaxalloc(struct uk_alloc *a)
{
	UK_ASSERT(mi_back && mi_back->pmaxalloc);
	return mi_back->pmaxalloc(mi_back);
}

static long mi_fe_pavailmem(struct uk_alloc *a)
{
	UK_ASSERT(mi_back && mi_back->pavailmem);
	return mi_back->pavailmem(mi_back);
}

static int mi_fe_addmem(struct uk_alloc *a, void *base, __sz size)
{
	UK_ASSERT(mi_back && mi_back->addmem);
	return mi_back->addmem(mi_back, base, size);
}

/* ------------------------------------------------------------------ */

void *uk_mimalloc_isr_malloc(__sz size)
{
	if (unlikely(!mi_back))
		return __NULL;
	return mi_back->malloc(mi_back, size);
}

void uk_mimalloc_isr_free(void *ptr)
{
	__sz size;
	unsigned int tier;

	if (!ptr)
		return;

	if (uk_mi_untag(ptr, &size, &tier) == 0) {
		if (tier == UK_MI_TIER_MIMALLOC)
			uk_mi_isr_push(uk_mi_raw(ptr));
		else
			mi_back->free(mi_back, uk_mi_raw(ptr));
		return;
	}

	if (mi_is_in_heap_region(ptr))
		uk_mi_isr_push(ptr);
	else
		mi_back->free(mi_back, ptr);
}

struct uk_alloc *uk_mimalloc_get(void)
{
	return mi_back ? &mi_fe : __NULL;
}

struct uk_alloc *uk_mimalloc_early_heap(void)
{
	return mi_back;
}

struct uk_alloc *uk_mimalloc_create(struct uk_alloc *back)
{
	void *probe;

	UK_ASSERT(back);
	if (mi_back)
		return &mi_fe; /* already up */

	mi_back = back;

	/* Unikernel tuning: everything is eagerly committed physical
	 * memory handed over by the early heap; no reservations, no
	 * overcommit, no decommit/purge (there is nothing to give
	 * back), no large/huge OS pages, no arenas. [Ticket 26eb5c4d50] */
	mi_option_set(mi_option_eager_commit, 1);
	/* Nothing is lazy on a physically-backed heap: without this,
	 * segments for the first allocations of every non-first thread
	 * are requested with commit=false (eager_commit_delay default
	 * 2), the prim answers ENOTSUP for !commit, and mi_malloc()
	 * silently returns NULL on exactly the short-lived worker
	 * threads this port exists to serve. [Ticket 26eb5c4d50] */
	mi_option_set(mi_option_eager_commit_delay, 0);
	mi_option_set(mi_option_arena_eager_commit, 1);
	mi_option_set(mi_option_purge_decommits, 0);
	mi_option_set(mi_option_purge_delay, -1);
	mi_option_set(mi_option_allow_large_os_pages, 0);
	mi_option_set(mi_option_reserve_huge_os_pages, 0);
	mi_option_set(mi_option_reserve_os_memory, 0);
	mi_option_set(mi_option_disallow_arena_alloc, 1);
	mi_option_set(mi_option_show_stats, 0);
	mi_option_set(mi_option_verbose, 0);

	mi_fe.malloc = mi_fe_malloc;
	mi_fe.calloc = mi_fe_calloc;
	mi_fe.realloc = mi_fe_realloc;
	mi_fe.posix_memalign = mi_fe_posix_memalign;
	mi_fe.memalign = mi_fe_memalign;
	mi_fe.free = mi_fe_free;
	mi_fe.palloc = mi_fe_palloc;
	mi_fe.pfree = mi_fe_pfree;
	mi_fe.pmaxalloc = mi_fe_pmaxalloc;
	mi_fe.pavailmem = mi_fe_pavailmem;
	mi_fe.availmem = uk_alloc_availmem_ifpages;
	mi_fe.maxalloc = uk_alloc_maxalloc_ifpages;
	mi_fe.addmem = mi_fe_addmem;
	uk_alloc_stats_reset(&mi_fe);

	/* Force full mimalloc init now (heap pull from the early heap)
	 * so the first real uk_malloc() cannot fail on lazy paths. */
	probe = mi_malloc_aligned(64, 16);
	if (unlikely(!probe)) {
		mi_back = __NULL;
		errno = ENOMEM;
		uk_pr_err("mimalloc: init probe failed (early heap avail: %ld pages)\n",
			  back->pavailmem(back));
		return __NULL;
	}
	mi_free(probe);

	uk_pr_info(
	    "mimalloc: general heap online, early heap %p serving segments\n",
	    back);
	return &mi_fe;
}

/*
 * [PROTOTYPE - do not land without review] Thread-exit reclaim
 * [Ticket 26eb5c4d50]
 *
 * Runs on the exiting thread itself from uk_thread_set_exited()
 * (termtab path), while its TLS and stack are still live, and hands
 * the per-thread mimalloc heap through the normal thread-done path:
 * the backing heap is collected and abandoned (its segments join the
 * subproc abandoned queue where visiting threads can steal them) and
 * the thread-local heap metadata goes back to mimalloc's td cache.
 *
 * Caveats keeping this a measurement prototype: the term callback
 * runs under the scheduler migration lock, which is not an
 * environment mimalloc was designed to be entered from (remote-free
 * paths take mimalloc locks outside any scheduler lock); a production
 * fix should reclaim from the thread GC/release point or a pthread
 * key destructor instead. The boot/root thread never terminates, so
 * its static main heap is untouched; threads without unikraft TLS
 * (no UKTLS flag) are skipped because their mimalloc thread id is not
 * trustworthy.
 */
static void uk_mi_thread_term(struct uk_thread *t __unused)
{
	if (likely(mi_tls_id != 0)) {
		mi_thread_done();
		mi_tls_id = 0;
	}
}

UK_THREAD_INIT_PRIO_FLAGS(0x0, uk_mi_thread_term, UK_PRIO_LATEST,
			  UK_THREAD_INITF_UKTLS);

int uk_mimalloc_switch_default(struct uk_alloc *early)
{
	struct uk_alloc *a = uk_mimalloc_create(early);
	int rc;

	if (!a)
		return -ENOMEM;

	rc = uk_alloc_set_default(a);
	if (rc)
		uk_pr_warn("mimalloc: could not become default heap (%d)\n",
			   rc);
	return rc;
}
