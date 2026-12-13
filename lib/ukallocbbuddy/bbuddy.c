/* SPDX-License-Identifier: MIT */
/*
 * MIT License
 ****************************************************************************
 * (C) 2003 - Rolf Neugebauer - Intel Research Cambridge
 * (C) 2005 - Grzegorz Milos - Intel Research Cambridge
 * (C) 2017 - Simon Kuenzer - NEC Europe Ltd.
 * (C) 2025 - Unikraft GmbH and The Unikraft Authors
 ****************************************************************************
 *
 *        File: mm.c
 *      Author: Rolf Neugebauer (neugebar@dcs.gla.ac.uk)
 *     Changes: Grzegorz Milos
 *     Changes: Simon Kuenzer <simon.kuenzer@neclab.eu>
 *     Changes: Nour-eddine Taleb <contact@noureddine.xyz>
 *     Changes: Andrei Tatar <ttr@unikraft.io>
 *
 *        Date: Aug 2003, changes Aug 2005, changes Oct 2017, changes Dec 2022,
 *              changes Feb/Jul 2025
 *
 * Environment: Unikraft
 * Description: buddy page allocator from Xen.
 *
 ****************************************************************************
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
#include <string.h>
#include <stddef.h>
#include <stdint.h>
#include <errno.h>

#include <uk/allocbbuddy.h>
#include <uk/alloc_impl.h>
#include <uk/arch/limits.h>
#include <uk/atomic.h>
#include <uk/bitops/bitscan.h>
#include <uk/lcpu.h>
#include <uk/print.h>
#if CONFIG_LIBUKLOCKSTAT
#include <uk/lockstat.h>
#endif
#include <uk/assert.h>
#include <uk/list.h>
#include <uk/paging.h>

struct chunk_head {
	struct uk_hlist_node link;
	unsigned int page_order;
};

#define CHUNK_END(buf, ord)                                                    \
	((void *)(((char *)(buf)) + (1ULL << ((ord) + __PAGE_SHIFT))))

/* Linked lists of free chunks of different powers-of-two in size. */
#define FREELIST_SIZE ((sizeof(void *) << 3) - __PAGE_SHIFT)
#define FREELIST_EMPTY(_l) uk_hlist_empty((_l))
#define FREELIST_ALIGNED(ptr, lvl)                                             \
	!((uintptr_t)(ptr) & ((1ULL << ((lvl) + __PAGE_SHIFT)) - 1))

/* keep a bitmap for each memory region separately */
struct uk_bbpalloc_memr {
	struct uk_bbpalloc_memr *next;
	unsigned long first_page;
	unsigned long nr_pages;
	unsigned long mm_alloc_bitmap_size;
	unsigned long *mm_alloc_bitmap;
};

struct uk_bbpalloc {
	unsigned long nr_free_pages;
	struct uk_hlist_head free_head[FREELIST_SIZE];
	struct uk_bbpalloc_memr *memr_head;
	/* Guards the free lists. Every instance takes this lock, with
	 * interrupts off, on every operation. The default heap is used
	 * by every core. A per-core heap can also receive a cross-core
	 * free: for example, one core frees a netbuf that another core
	 * allocated. Without the lock, such use corrupts the free
	 * lists. [Ticket d4c2a6bd2a, 5bec1639dc] */
	unsigned int lock;
	/* Set once the ENOMEM path has printed its detailed diagnosis
	 * for this instance, so the serial does not flood on a failing
	 * loop. Guarded by the lock like everything else here.
	 * [Ticket 178] */
	unsigned int nomem_warned;
	/* Optional grow hook, set once at boot by ukboot [Ticket
	 * 5761806920]: called by bbuddy_palloc with the allocator lock
	 * DROPPED and interrupts enabled, after a request failed inside
	 * the domain. The hook maps fresh frames and calls the instance
	 * addmem before returning 0; palloc then retries once. NULL (the
	 * default, and every per-core instance) keeps the fixed-domain
	 * behavior byte-for-byte.
	 */
	int (*grow)(void *ctx, unsigned long num_pages);
	void *grow_ctx;
};

/*
 * Take the allocator lock with interrupts off. The lock word guards
 * the free lists. Turning interrupts off stops an interrupt handler
 * on the lock holder from allocating or freeing on the same core. The
 * return value carries the saved interrupt flags to the matching
 * unlock. [Ticket f9d24435b8]
 */
static inline unsigned long bbuddy_lock(struct uk_bbpalloc *b)
{
	unsigned long flags = uk_lcpu_save_irqf();
	unsigned int exp = 0;
#if CONFIG_LIBUKLOCKSTAT
	/* Acquire-side wait is timed here; the counter is updated once
	 * the lock word is ours, so it stays off the release path. The
	 * CAS loop only runs when another CPU held the lock, so a single
	 * trip marks this acquisition contended. [Ticket afeafc9837]
	 */
	__u64 ls_t0 = uk_lockstat_tsc();
	int ls_cont = 0;
#endif

	while (!uk_compare_exchange_n(&b->lock, &exp, 1u)) {
		exp = 0;
#if CONFIG_LIBUKLOCKSTAT
		ls_cont = 1;
#endif
	}
#if CONFIG_LIBUKLOCKSTAT
	uk_lockstat_add(UK_LS_ALLOCBBUDDY,
			uk_lockstat_delta(ls_t0, uk_lockstat_tsc()),
			ls_cont);
#endif

	return flags;
}

static inline void bbuddy_unlock(struct uk_bbpalloc *b, unsigned long flags)
{
	uk_exchange_n(&b->lock, 0u);
	uk_lcpu_restore_irqf(flags);
}

#if CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY
/* Provide sanity checking of freelists, walking their length and checking
 * for consistency. Useful when suspecting memory corruption.
 */

#include <uk/paging.h>
#define _FREESAN_NONCANON(x) ((x) && (~(uintptr_t)(x)))
#define _FREESAN_BAD_CHUNKPTR(x)                                               \
	(((uintptr_t)x & (sizeof(void *) - 1)) ||                              \
	 _FREESAN_NONCANON((uintptr_t)(x) >>                                   \
			   UK_PAGING_PAGE_Lx_SHIFT(UK_PAGING_PT_LEVELS - 1)))

#define _FREESAN_LOCFMT "\t@ %p (free_head[%zu](%p) + %zu): "

#define _FREESAN_HEAD(head, ord)                                               \
	do {                                                                   \
		size_t off = 0;                                                \
		struct chunk_head *c;                                          \
                                                                               \
		uk_hlist_for_each_entry(c, (head), link)                       \
		{                                                              \
			if (_FREESAN_BAD_CHUNKPTR(c)) {                        \
				uk_pr_err(                                     \
				    "Invalid chunk pointer" _FREESAN_LOCFMT    \
				    "\n",                                      \
				    c, (ord), (head), off);                    \
				break;                                         \
			}                                                      \
			if (!FREELIST_ALIGNED(c, (ord)))                       \
				uk_pr_err("Unaligned chunk" _FREESAN_LOCFMT    \
					  "%p not aligned to %llx boundary\n", \
					  c, (ord), (head), off, c,            \
					  BBUDDY_LEN((ord)));                  \
			if (c->page_order != (ord))                            \
				uk_pr_err("Bad page level" _FREESAN_LOCFMT     \
					  "got %u, expected %zu\n",            \
					  c, (ord), (head), off,               \
					  c->page_order, (ord));               \
			if (!c->link.pprev || *c->link.pprev != &c->link)      \
				uk_pr_err("Bad backlink" _FREESAN_LOCFMT       \
					  "got %p, expected %p\n",             \
					  c, (ord), (head), off,               \
					  c->link.pprev ? *c->link.pprev       \
							: NULL,                \
					  &c->link);                           \
		}                                                              \
	} while (0)

#define freelist_sanitycheck(free_head)                                        \
	for (size_t i = 0; i < FREELIST_SIZE; i++)                             \
	_FREESAN_HEAD(&(free_head)[i], i)

#else /* !CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY */

#define freelist_sanitycheck(x)                                                \
	do {                                                                   \
	} while (0)

#endif /* CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY */

/*********************
 * ALLOCATION BITMAP
 *  One bit per page of memory. Bit set => page is allocated.
 *
 * Hint regarding bitwise arithmetic in map_{alloc,free}:
 *  -(1<<n)  sets all bits >= n.
 *  (1<<n)-1 sets all bits <  n.
 * Variable names in map_{alloc,free}:
 *  *_idx == Index into `mm_alloc_bitmap' array.
 *  *_off == Bit offset within an element of the `mm_alloc_bitmap' array.
 */
#define BITS_PER_BYTE 8
#define BYTES_PER_MAPWORD (sizeof(unsigned long))
#define PAGES_PER_MAPWORD (BYTES_PER_MAPWORD * BITS_PER_BYTE)

static inline struct uk_bbpalloc_memr *map_get_memr(struct uk_bbpalloc *b,
						    unsigned long page_va)
{
	struct uk_bbpalloc_memr *memr = NULL;

	/*
	 * Find bitmap of according memory region
	 * This is a linear search but it is expected that we have only a few
	 * of them. It should be just one region in most cases
	 */
	for (memr = b->memr_head; memr != NULL; memr = memr->next)
		if ((page_va >= memr->first_page) &&
		    (page_va <
		     (memr->first_page + (memr->nr_pages << __PAGE_SHIFT))))
			return memr;

	/*
	 * No region found
	 */
	return NULL;
}

static inline unsigned long allocated_in_map(struct uk_bbpalloc *b,
					     unsigned long page_va)
{
	struct uk_bbpalloc_memr *memr = map_get_memr(b, page_va);
	unsigned long page_idx;
	unsigned long bm_idx, bm_off;

	/* treat pages outside of region as allocated */
	if (!memr)
		return 1;

	page_idx = (page_va - memr->first_page) >> __PAGE_SHIFT;
	bm_idx = page_idx / PAGES_PER_MAPWORD;
	bm_off = page_idx & (PAGES_PER_MAPWORD - 1);

	return ((memr)->mm_alloc_bitmap[bm_idx] & (1UL << bm_off));
}

static void map_alloc(struct uk_bbpalloc *b, uintptr_t first_page,
		      unsigned long nr_pages)
{
	struct uk_bbpalloc_memr *memr;
	unsigned long first_page_idx, end_page_idx;
	unsigned long start_off, end_off, curr_idx, end_idx;

	/*
	 * In case there was no memory region found, the allocator
	 * is in a really bad state. It means that the specified page
	 * region is not covered by our allocator.
	 */
	memr = map_get_memr(b, first_page);
	UK_ASSERT(memr != NULL);
	UK_ASSERT((first_page + (nr_pages << __PAGE_SHIFT)) <=
		  (memr->first_page + (memr->nr_pages << __PAGE_SHIFT)));

	first_page -= memr->first_page;
	first_page_idx = first_page >> __PAGE_SHIFT;
	curr_idx = first_page_idx / PAGES_PER_MAPWORD;
	start_off = first_page_idx & (PAGES_PER_MAPWORD - 1);
	end_page_idx = first_page_idx + nr_pages;
	end_idx = end_page_idx / PAGES_PER_MAPWORD;
	end_off = end_page_idx & (PAGES_PER_MAPWORD - 1);

	if (curr_idx == end_idx) {
		memr->mm_alloc_bitmap[curr_idx] |=
		    ((1UL << end_off) - 1) & -(1UL << start_off);
	} else {
		memr->mm_alloc_bitmap[curr_idx] |= -(1UL << start_off);
		while (++curr_idx < end_idx)
			memr->mm_alloc_bitmap[curr_idx] = ~0UL;
		memr->mm_alloc_bitmap[curr_idx] |= (1UL << end_off) - 1;
	}

	b->nr_free_pages -= nr_pages;
}

static void map_free(struct uk_bbpalloc *b, uintptr_t first_page,
		     unsigned long nr_pages)
{
	struct uk_bbpalloc_memr *memr;
	unsigned long first_page_idx, end_page_idx;
	unsigned long start_off, end_off, curr_idx, end_idx;

	/*
	 * In case there was no memory region found, the allocator
	 * is in a really bad state. It means that the specified page
	 * region is not covered by our allocator.
	 */
	memr = map_get_memr(b, first_page);
	UK_ASSERT(memr != NULL);
	UK_ASSERT((first_page + (nr_pages << __PAGE_SHIFT)) <=
		  (memr->first_page + (memr->nr_pages << __PAGE_SHIFT)));

	first_page -= memr->first_page;
	first_page_idx = first_page >> __PAGE_SHIFT;
	curr_idx = first_page_idx / PAGES_PER_MAPWORD;
	start_off = first_page_idx & (PAGES_PER_MAPWORD - 1);
	end_page_idx = first_page_idx + nr_pages;
	end_idx = end_page_idx / PAGES_PER_MAPWORD;
	end_off = end_page_idx & (PAGES_PER_MAPWORD - 1);

	if (curr_idx == end_idx) {
		memr->mm_alloc_bitmap[curr_idx] &=
		    -(1UL << end_off) | ((1UL << start_off) - 1);
	} else {
		memr->mm_alloc_bitmap[curr_idx] &= (1UL << start_off) - 1;
		while (++curr_idx != end_idx)
			memr->mm_alloc_bitmap[curr_idx] = 0;
		memr->mm_alloc_bitmap[curr_idx] &= -(1UL << end_off);
	}

	b->nr_free_pages += nr_pages;
}

/* Number of pages covered by page order `ord` */
#define BBUDDY_PAGES(ord) (1ULL << (ord))

/* Bit corresponding to page order `ord`; identical to size of chunk at `ord` */
#define BBUDDY_LEN(ord) (BBUDDY_PAGES((ord)) << __PAGE_SHIFT)

/* Address of buddy page of `ptr` at page order `ord` */
#define BBUDDY_BUDDY_ADDR(ptr, ord)                                            \
	((void *)(((uintptr_t)(ptr)) ^ BBUDDY_LEN(ord)))

/* Non-zero if `ptr` would be the head buddy in page order `ord` */
#define BBUDDY_ISHEAD(ptr, ord) (!(((uintptr_t)(ptr)) & BBUDDY_LEN(ord)))

/* return log of the next power of two of passed number */
static inline unsigned long num_pages_to_order(unsigned long num_pages)
{
	UK_ASSERT(num_pages != 0);

	/* uk_mssbl has undefined behavior when called with zero */
	if (num_pages == 1)
		return 0;

	/* uk_mssbl(num_pages - 1) returns log of the previous power of two
	 * of num_pages. uk_mssbl is called with `num_pages - 1` and not
	 * `num_pages` to handle the case where num_pages is already a power
	 * of two.
	 */
	return uk_mssbl(num_pages - 1) + 1;
}

/* return the highest page order that `ptr` is aligned to, up to maxord */
static inline unsigned long ptr_order(void *ptr, unsigned long maxord)
{
	unsigned long v = (uintptr_t)ptr;

	UK_ASSERT(IS_ALIGNED(v, __PAGE_SIZE));
	v >>= __PAGE_SHIFT;
	if (!v)
		return maxord; /* page 0 is aligned to any order */
	return MIN(uk_lssbl(v), maxord);
}

/* return the highest power of two less than or equal to num_pages */
static inline unsigned long npages_order(unsigned long num_pages)
{
	UK_ASSERT(num_pages);
	return uk_mssbl(num_pages);
}

/*********************
 * BINARY BUDDY PAGE ALLOCATOR
 */

/**
 * INTERNAL. Trim chunk `ch` of page order `ord` down to `num_pages` pages.
 *
 * Page-order-sized chunks are trimmed off the end of `ch` and placed back into
 * their respective freelists as needed.
 */
static inline void bbuddy_trim(struct uk_bbpalloc *b, struct chunk_head *ch,
			       size_t ord, unsigned long num_pages)
{
	size_t spare_pages;
	size_t spare_ord;
	size_t spare_len;
	char *spare_end;
	struct chunk_head *spare_ch;

	UK_ASSERT(ch->page_order == ord);

	spare_pages = BBUDDY_PAGES(ord) - num_pages;
	spare_end = CHUNK_END(ch, ord);
	while (spare_pages) {
		spare_ord = npages_order(spare_pages);
		spare_len = BBUDDY_LEN(spare_ord);
		spare_ch = (struct chunk_head *)(spare_end - spare_len);

		UK_ASSERT(spare_ord < FREELIST_SIZE);
		UK_ASSERT(BBUDDY_PAGES(spare_ord) <= spare_pages);

		/* Populate chunk & link in */
		spare_ch->page_order = spare_ord;
		uk_hlist_add_head(&spare_ch->link, &b->free_head[spare_ord]);

		spare_pages -= BBUDDY_PAGES(spare_ord);
		spare_end -= BBUDDY_LEN(spare_ord);
	}
}

/* `transient` marks an in-domain miss that the grow hook may yet cover:
 * the ENOMEM diagnostics (and the penomem stat) stay off the serial and
 * off the counters until the final attempt, so a workload that grows
 * through is never reported as having failed. [Ticket 5761806920]
 */
static void *bbuddy_palloc_nolock(struct uk_alloc *a, unsigned long num_pages,
				  int transient)
{
	struct uk_bbpalloc *const b = (struct uk_bbpalloc *)&a->priv;
	struct chunk_head *alloc_ch;
	size_t ord;

	UK_ASSERT(a);
	UK_ASSERT(num_pages);
	freelist_sanitycheck(b->free_head);

	ord = num_pages_to_order(num_pages);
	/* Find the smallest order of free memory that satisfies the request */
	while (ord < FREELIST_SIZE && FREELIST_EMPTY(&b->free_head[ord]))
		ord++;
	/* We use >= as ord may have been set arbitrarily high by num_pages */
	if (ord >= FREELIST_SIZE)
		goto err_nomem;

	/* Grab & unlink a chunk */
	alloc_ch =
	    uk_hlist_entry(b->free_head[ord].first, struct chunk_head, link);
	uk_hlist_del(&alloc_ch->link);
	UK_ASSERT(FREELIST_ALIGNED(alloc_ch, ord));

	/* Trim off any extra pages off the end */
	bbuddy_trim(b, alloc_ch, ord, num_pages);

	/* Mark as in use and return */
	map_alloc(b, (uintptr_t)alloc_ch, num_pages);

	uk_alloc_stats_count_palloc(a, (void *)alloc_ch, num_pages);
	freelist_sanitycheck(b->free_head);

	return (void *)alloc_ch;

err_nomem:
	if (transient) {
		errno = ENOMEM;
		return NULL;
	}
	if (!b->nomem_warned) {
		/* [Ticket 178] First failure for this instance: name the
		 * ceiling and why it exists. The domain is the memory this
		 * allocator was initialized with (for the default heap: the
		 * eagerly mapped run ukboot sized) and it never grows into
		 * frames the frame allocator still holds. Free pages inside
		 * the domain tell an exhausted heap apart from a request
		 * larger than any single free block.
		 */
		struct uk_bbpalloc_memr *memr;
		unsigned long total_pages = 0, domain_base = 0;

		b->nomem_warned = 1;
		for (memr = b->memr_head; memr; memr = memr->next) {
			total_pages += memr->nr_pages;
			/* Regions are prepended, so the last one walked
			 * is the region the instance was initialized
			 * with. first_page is the start address, despite
			 * the name.
			 */
			domain_base = memr->first_page;
		}
		uk_pr_warn("bbuddy: out of memory in domain 0x%lx+%lu MiB (%lu of %lu pages free there): cannot serve %lu pages. The domain is fixed at init; RAM beyond it stays with the frame allocator [Ticket 178]\n",
			   domain_base,
			   (unsigned long)((total_pages << __PAGE_SHIFT)
					   >> 20),
			   b->nr_free_pages, total_pages, num_pages);
	}
	uk_pr_warn("%p: Cannot handle palloc request of %lu: Out of memory\n",
		   a, num_pages);

	uk_alloc_stats_count_penomem(a, num_pages);
	errno = ENOMEM;
	return NULL;
}

static void *bbuddy_palloc(struct uk_alloc *a, unsigned long num_pages)
{
	struct uk_bbpalloc *const b = (struct uk_bbpalloc *)&a->priv;
	unsigned long flags;
	void *obj;

	flags = bbuddy_lock(b);
	obj = bbuddy_palloc_nolock(a, num_pages, b->grow != NULL);
	bbuddy_unlock(b, flags);

	/* [Ticket 5761806920] The miss happened with the domain
	 * exhausted (or the request larger than any free chunk). With
	 * the lock DROPPED - never holding b->lock, so the grower may
	 * take it via addmem and may fault-free map - ask the hook for
	 * fresh memory and retry once. One retry bounds the loop: a
	 * second miss is terminal and prints the full diagnosis.
	 */
	if (!obj && b->grow && b->grow(b->grow_ctx, num_pages) == 0) {
		flags = bbuddy_lock(b);
		obj = bbuddy_palloc_nolock(a, num_pages, 0);
		bbuddy_unlock(b, flags);
	}
	return obj;
}

/**
 * INTERNAL. Maximally merge chunk `*chp` of order `ord` with any free buddies,
 * updating its value along the way.
 *
 * `*chp` must be marked as "allocated" in bbuddy's bookkeeping.
 *
 * The merge process for a given to-be-freed chunk is:
 * 1. calculate ch's buddy's starting page address using BBUDDY_BUDDY_ADDR
 * 2. check in the bitmap whether that page is allocated or free
 *   - if allocated, we know buddy cannot be free, so we stop
 *   - if free, we know it has to be a chunk head (see below), and thus has
 *     valid metadata
 * 3. read chunk_head from starting page to determine buddy's actual size/order
 *   - if it matches our own, we can merge and move onto a higher order
 *   - if it differs, we stop
 *
 * Generally speaking, a page marked free in the bitmap is a chunk head of order
 * ord if-and-only-if:
 * (a) the page is aligned to that particular order (all bits < ord are 0), AND
 * (b) the page is not part of a chunk of larger order
 *
 * In the particular care of bbuddy_merge(ch):
 * (a) is guaranteed because ch is aligned to ord, and thus its candidate buddy
 * must necessarily be aligned too.
 * (b) is guaranteed to never happen, as buddy would need ch to already be free
 * in order to form a larger order chunk
 *
 * @return Order of `*ch` after merging
 */
static inline size_t bbuddy_merge(struct uk_bbpalloc *b,
				  struct chunk_head **chp, size_t ord)
{
	struct chunk_head *ch = *chp;
	struct chunk_head *buddy;

	/* After successfully merging with our first buddy, we may be able to
	 * merge again with a higher-order buddy, and so on, up to max order.
	 */
	while (ord < FREELIST_SIZE - 1) {
		/* It is safe to deref this only if marked free in bitmap */
		buddy = BBUDDY_BUDDY_ADDR(ch, ord);

		/* Stop if buddy is not free or of wrong order */
		if (allocated_in_map(b, (uintptr_t)buddy) ||
		    buddy->page_order != ord)
			break;

		if (BBUDDY_ISHEAD(buddy, ord))
			/* buddy is predecessor; merge downwards */
			ch = buddy;
		/* else: ch is already correct base, increase ord to merge up */

		/* Unlink buddy from freelist & continue to next order */
		uk_hlist_del(&buddy->link);
		ord++;
	}
	*chp = ch;
	return ord;
}

static void bbuddy_pfree_nolock(struct uk_alloc *a, void *obj,
				unsigned long num_pages)
{
	struct uk_bbpalloc *const b = (struct uk_bbpalloc *)&a->priv;
	char *base = obj;
	size_t freed_pages;
	size_t ord;
	struct chunk_head *ch;

	UK_ASSERT(a);
	UK_ASSERT(obj);
	UK_ASSERT(num_pages);
	UK_ASSERT(IS_ALIGNED((uintptr_t)obj, __PAGE_SIZE));

	uk_alloc_stats_count_pfree(a, obj, num_pages);
	freelist_sanitycheck(b->free_head);

	/* Since obj can span an arbitrary page range, we may need to return it
	 * in multiple page-order-sized chunks. At each iteration we pick the
	 * largest chunk size permitted by alignment, attempt to merge it with
	 * any free buddies, then link it into the appropriate freelist.
	 */
	do {
		ord = ptr_order(base, npages_order(num_pages));
		freed_pages = BBUDDY_PAGES(ord);
		ch = (struct chunk_head *)base;

		UK_ASSERT(ord < FREELIST_SIZE);
		UK_ASSERT(freed_pages <= num_pages);

		ord = bbuddy_merge(b, &ch, ord);

		/* Populate chunk (must be done before marking free) */
		ch->page_order = ord;
		/* Mark pages as free (must be done before linking in) */
		map_free(b, (uintptr_t)base, freed_pages);
		/* Link into freelist */
		uk_hlist_add_head(&ch->link, &b->free_head[ord]);

		num_pages -= freed_pages;
		base += freed_pages * __PAGE_SIZE;
	} while (num_pages);

	freelist_sanitycheck(b->free_head);
}

static void bbuddy_pfree(struct uk_alloc *a, void *obj, unsigned long num_pages)
{
	struct uk_bbpalloc *const b = (struct uk_bbpalloc *)&a->priv;
	unsigned long flags;

	flags = bbuddy_lock(b);
	bbuddy_pfree_nolock(a, obj, num_pages);
	bbuddy_unlock(b, flags);
}

static long bbuddy_pmaxalloc_nolock(struct uk_alloc *a)
{
	struct uk_bbpalloc *b;
	size_t i, order;

	UK_ASSERT(a != NULL);
	b = (struct uk_bbpalloc *)&a->priv;

	/* Find biggest order that has still elements available */
	order = FREELIST_SIZE;
	for (i = 0; i < FREELIST_SIZE; i++)
		if (!FREELIST_EMPTY(&b->free_head[i]))
			order = i;
	if (order == FREELIST_SIZE)
		return 0; /* no memory left */

	return (long)(1 << order);
}

static long bbuddy_pmaxalloc(struct uk_alloc *a)
{
	struct uk_bbpalloc *const b = (struct uk_bbpalloc *)&a->priv;
	unsigned long flags;
	long ret;

	/* The walk reads the free list heads. A concurrent alloc or
	 * free updates them, so take the lock. [Ticket 5bec1639dc] */
	flags = bbuddy_lock(b);
	ret = bbuddy_pmaxalloc_nolock(a);
	bbuddy_unlock(b, flags);

	return ret;
}

static long bbuddy_pavailmem(struct uk_alloc *a)
{
	struct uk_bbpalloc *b;
	unsigned long flags;
	long ret;

	UK_ASSERT(a != NULL);
	b = (struct uk_bbpalloc *)&a->priv;

	/* nr_free_pages moves with every alloc and free. Read it
	 * under the lock so the answer cannot be a torn update.
	 * [Ticket 5bec1639dc] */
	flags = bbuddy_lock(b);
	ret = (long)b->nr_free_pages;
	bbuddy_unlock(b, flags);

	return ret;
}

static int bbuddy_addmem_nolock(struct uk_alloc *a, void *base, size_t len)
{
	struct uk_bbpalloc *b;
	struct uk_bbpalloc_memr *memr;
	size_t memr_size;
	unsigned long i;
	struct chunk_head *ch;
	uintptr_t min, max, range;

	UK_ASSERT(a != NULL);
	UK_ASSERT(base != NULL);
	b = (struct uk_bbpalloc *)&a->priv;

	freelist_sanitycheck(b->free_head);

	min = UK_PAGING_PAGE_ALIGN_UP((uintptr_t)base);
	max = UK_PAGING_PAGE_ALIGN_DOWN((uintptr_t)base + (uintptr_t)len);
	if (max < min) {
		uk_pr_err("%"__PRIuptr
			  ": Failed to add memory region %"__PRIuptr
			  "-%"__PRIuptr
			  ": Invalid range after applying page alignments\n",
			  (uintptr_t)a, (uintptr_t)base,
			  (uintptr_t)base + (uintptr_t)len);
		return -EINVAL;
	}

	range = max - min;

	/* We should have at least one page for bitmap tracking
	 * and one page for data.
	 */
	if (range < UK_PAGING_PAGE_ALIGN_UP(sizeof(*memr) + BYTES_PER_MAPWORD) +
			__PAGE_SIZE) {
		uk_pr_err("%"__PRIuptr
			  ": Failed to add memory region %"__PRIuptr
			  "-%"__PRIuptr
			  ": Not enough space after applying page alignments\n",
			  (uintptr_t)a, (uintptr_t)base,
			  (uintptr_t)base + (uintptr_t)len);
		return -EINVAL;
	}

	memr = (struct uk_bbpalloc_memr *)min;

	/*
	 * The number of pages is found by solving the inequality:
	 *
	 * sizeof(*memr) + bitmap_size + page_num * page_size <= range
	 *
	 * where: bitmap_size = page_num / BITS_PER_BYTE
	 *
	 */
	memr->nr_pages = range >> __PAGE_SHIFT;
	memr->mm_alloc_bitmap = (unsigned long *)(min + sizeof(*memr));
	memr_size = UK_PAGING_PAGE_ALIGN_UP(
	    sizeof(*memr) + DIV_ROUND_UP(memr->nr_pages, BITS_PER_BYTE));
	memr->mm_alloc_bitmap_size = memr_size - sizeof(*memr);

	min += memr_size;
	range -= memr_size;
	memr->nr_pages -= memr_size >> __PAGE_SHIFT;

	/*
	 * Initialize region's bitmap
	 */
	memr->first_page = min;
	/* add to list */
	memr->next = b->memr_head;
	b->memr_head = memr;

	/* All allocated by default. */
	memset(memr->mm_alloc_bitmap, (unsigned char)~0,
	       memr->mm_alloc_bitmap_size);

	/* free up the memory we've been given to play with */
	map_free(b, min, memr->nr_pages);

	while (range != 0) {
		/*
		 * Next chunk is limited by alignment of min, but also
		 * must not be bigger than remaining range.
		 */
		for (i = __PAGE_SHIFT; (1UL << (i + 1)) <= range; i++)
			if (min & (1UL << i))
				break;

		uk_pr_debug("%"__PRIuptr
			    ": Add allocate unit %"__PRIuptr
			    " - %"__PRIuptr
			    " (order %lu)\n",
			    (uintptr_t)a, min, (uintptr_t)(min + (1UL << i)),
			    (i - __PAGE_SHIFT));

		ch = (struct chunk_head *)min;
		min += 1UL << i;
		range -= 1UL << i;
		i -= __PAGE_SHIFT;
		ch->page_order = i;
		uk_hlist_add_head(&ch->link, &b->free_head[i]);
	}

	freelist_sanitycheck(b->free_head);

	return 0;
}

static int bbuddy_addmem(struct uk_alloc *a, void *base, size_t len)
{
	struct uk_bbpalloc *b;
	unsigned long flags;
	int ret;

	b = (struct uk_bbpalloc *)&a->priv;
	flags = bbuddy_lock(b);
	ret = bbuddy_addmem_nolock(a, base, len);
	bbuddy_unlock(b, flags);
	return ret;
}

static struct uk_alloc *bbuddy_init(void *base, size_t len)
{
	struct uk_alloc *a;
	struct uk_bbpalloc *b;
	size_t metalen;
	uintptr_t min, max;
	unsigned long i;

	min = UK_PAGING_PAGE_ALIGN_UP((uintptr_t)base);
	max = UK_PAGING_PAGE_ALIGN_DOWN((uintptr_t)base + (uintptr_t)len);
	UK_ASSERT(max > min);

	/* Allocate space for allocator descriptor */
	metalen = UK_PAGING_PAGE_ALIGN_UP(sizeof(*a) + sizeof(*b));

	/* enough space for allocator available? */
	if (min + metalen > max) {
		uk_pr_err("Not enough space for allocator: %"__PRIsz
			  " B required but only %"__PRIuptr
			  " B usable\n",
			  metalen, (max - min));
		return NULL;
	}

	a = (struct uk_alloc *)min;
	uk_pr_info("Initialize binary buddy allocator %"__PRIuptr
		   "\n",
		   (uintptr_t)a);
	min += metalen;
	memset(a, 0, metalen);
	b = (struct uk_bbpalloc *)&a->priv;

	for (i = 0; i < FREELIST_SIZE; i++)
		UK_INIT_HLIST_HEAD(&b->free_head[i]);
	b->memr_head = NULL;
	b->lock = 0;

	/* initialize and register allocator interface */
	uk_alloc_init_palloc(a, bbuddy_palloc, bbuddy_pfree, bbuddy_pmaxalloc,
			     bbuddy_pavailmem, bbuddy_addmem);

	if (max > min)
		/* add left memory - ignore return value */
		bbuddy_addmem(a, (void *)(min), (size_t)(max - min));

	return a;
}

/* [Ticket 178] Report the address domain this instance can hand out:
 * the total bytes across every region added to it, and the lowest
 * address through `base`. The default heap is one contiguous region, so
 * there this is exactly the span the allocator serves; an instance
 * grown with uk_alloc_addmem() over discontiguous memory reports the
 * size of the union. Diagnostics and tests: the walk takes the
 * allocator lock. Returns 0 if `a` is not a bbuddy instance.
 */
/* [Ticket 5761806920] Install the grow hook. Call exactly once, at boot,
 * before any other CPU allocates: the fields are read lock-free on the
 * ENOMEM path. Returns -EINVAL for non-bbuddy instances.
 */
int uk_allocbbuddy_set_grow(struct uk_alloc *a,
			    int (*grow)(void *ctx, unsigned long num_pages),
			    void *ctx)
{
	struct uk_bbpalloc *b;

	if (!a || a->palloc != bbuddy_palloc)
		return -EINVAL;
	b = (struct uk_bbpalloc *)&a->priv;
	b->grow = grow;
	b->grow_ctx = ctx;
	return 0;
}

__sz uk_allocbbuddy_domain(struct uk_alloc *a, __uptr *base)
{
	struct uk_bbpalloc *b;
	struct uk_bbpalloc_memr *memr, *lowest = NULL;
	unsigned long total_pages = 0;
	unsigned long flags;

	if (!a || a->palloc != bbuddy_palloc)
		return 0;
	b = (struct uk_bbpalloc *)&a->priv;

	flags = bbuddy_lock(b);
	for (memr = b->memr_head; memr; memr = memr->next) {
		total_pages += memr->nr_pages;
		if (!lowest || memr->first_page < lowest->first_page)
			lowest = memr;
	}
	bbuddy_unlock(b, flags);

	/* memr->first_page is the region's start address, despite the
	 * name: map_alloc() is called with chunk addresses.
	 */
	if (base)
		*base = (__uptr)lowest->first_page;
	return (__sz)(total_pages << __PAGE_SHIFT);
}

struct uk_alloc *uk_allocbbuddy_init(void *base, size_t len)
{
	return bbuddy_init(base, len);
}

struct uk_alloc *uk_allocbbuddy_init_shared(void *base, size_t len)
{
	/* All instances lock now. Keep this entry point so existing
	 * call sites keep building. [Ticket 5bec1639dc] */
	return uk_allocbbuddy_init(base, len);
}
