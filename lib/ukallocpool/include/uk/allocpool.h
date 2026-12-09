/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Simple memory pool using LIFO principle
 *
 * Authors: Simon Kuenzer <simon.kuenzer@neclab.eu>
 *
 *
 * Copyright (c) 2020, NEC Laboratories Europe GmbH, NEC Corporation,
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

#ifndef __LIBUKALLOCPOOL_H__
#define __LIBUKALLOCPOOL_H__

#include <stdbool.h>

#include <uk/alloc.h>

#ifdef __cplusplus
extern "C" {
#endif

struct uk_allocpool;

/* Arena alignment for pools intended to sit on a single 2 MiB aligned,
 * contiguous span - the per-queue NetKraft uk_netbuf RX/TX pools. Huge
 * PTE mapping of such arenas is Phase 2.3 (ticket 3dd0a856b0); this
 * alignment is what makes the span mergeable later on.
 * [Ticket 30f5e4b2de]
 */
#define UK_ALLOCPOOL_ARENA_ALIGN_2MB ((__sz)(2 * 1024 * 1024))

/**
 * SMP USE MODEL - per-queue (single-owner) pools:
 *  - Objects must only be taken on the CPU that owns the pool (the CPU
 *    that created it, or the CPU bound with uk_allocpool_set_owner()).
 *    With CONFIG_LIBUKALLOCPOOL_SANITY, retrieval on a foreign CPU is
 *    caught by an assert.
 *  - Objects may be returned from any CPU: foreign returns are staged
 *    on a lock-protected ingress list and drained by the owner on its
 *    next take(), so the owner's steady-state path takes no locks. A
 *    foreign-CPU uk_allocpool_return_batch() stages the whole batch
 *    under one ingress-lock acquisition.
 *  - Owner-side operations mask interrupts around the owner-private
 *    bookkeeping (free list, bump cursor, counters), following the
 *    allocator locking convention, so returning an object from an ISR
 *    running on the owner CPU is supported; taking objects from an
 *    ISR is not (the drain in take() is owner-thread work).
 *  - uk_allocpool_set_owner() and uk_allocpool_free() require the pool
 *    to be quiescent: no other operation may be in flight on any CPU
 *    while they run (see their kernel-doc).
 *  - With CONFIG_LIBUKALLOCPOOL_SANITY, returning an object that does
 *    not belong to the pool's arena is asserted instead of corrupting
 *    the receiving pool.
 * [Ticket 30f5e4b2de, 4ca1128fb3]
 */

/**
 * Computes the required memory for a pool allocation.
 *
 * @param obj_count
 *  Number of objects that are allocated with the pool.
 * @param obj_len
 *  Size of one object (bytes).
 * @param obj_align
 *  Alignment requirement for each pool object.
 * @return
 *  Number of bytes needed for pool allocation.
 */
__sz uk_allocpool_reqmem(unsigned int obj_count, __sz obj_len, __sz obj_align);

/**
 * Allocates a memory pool on a parent allocator.
 *
 * @param parent
 *  Allocator on which the pool will be allocated.
 * @param obj_count
 *  Number of objects that are allocated with the pool.
 * @param obj_len
 *  Size of one object (bytes).
 * @param obj_align
 *  Alignment requirement for each pool object.
 * @return
 *  - (NULL): If allocation failed (e.g., ENOMEM).
 *  - pointer to allocated pool.
 */
struct uk_allocpool *uk_allocpool_alloc(struct uk_alloc *parent,
					unsigned int obj_count, __sz obj_len,
					__sz obj_align);

/**
 * Allocates a memory pool on a parent allocator, backed by a single
 * contiguous arena aligned to `arena_align` bytes.
 *
 * Use this for per-queue object pools that should sit on a 2 MiB
 * aligned span (UK_ALLOCPOOL_ARENA_ALIGN_2MB).
 *
 * @param parent
 *  Allocator the arena is taken from (must support uk_memalign()).
 * @param obj_count
 *  Number of objects that are allocated with the pool.
 * @param obj_len
 *  Size of one object (bytes).
 * @param obj_align
 *  Alignment requirement for each pool object.
 * @param arena_align
 *  Power-of-2 alignment requirement for the arena base address.
 * @return
 *  - (NULL): If allocation failed (e.g., ENOMEM).
 *  - pointer to allocated pool.
 */
struct uk_allocpool *uk_allocpool_alloc_aligned(struct uk_alloc *parent,
						unsigned int obj_count,
						__sz obj_len, __sz obj_align,
						__sz arena_align);

/**
 * Frees a memory pool that was allocated with
 * uk_allocpool_alloc(). The memory is returned to
 * the parent allocator.
 * Note: Please make sure that all taken objects
 * are returned to the pool before free'ing the
 * pool.
 * On SMP the pool must be released on its owner
 * CPU (same single-owner discipline as take()):
 * outstanding foreign-CPU returns are drained
 * into the owner's free list first.
 * QUIESCE REQUIREMENT [Ticket 4ca1128fb3]: as with set_owner(), no
 * other CPU may be running an operation on the pool while it is
 * released - the drain and the all-returned check below the owner
 * assert only cover returns that already reached the ingress list;
 * a foreign return racing with teardown would write into a freed
 * arena.
 *
 * @param p
 *  Pointer to memory pool that will be free'd.
 */
void uk_allocpool_free(struct uk_allocpool *p);

/**
 * Initializes a memory pool on a given memory range.
 *
 * @param base
 *  Base address of memory range.
 * @param len
 *  Length of memory range (bytes).
 * @param obj_len
 *  Size of one object (bytes).
 * @param obj_align
 *  Alignment requirement for each pool object.
 * @return
 *  - (NULL): Not enough memory for pool.
 *  - pointer to initializes pool.
 */
struct uk_allocpool *uk_allocpool_init(void *base, __sz len, __sz obj_len,
				       __sz obj_align);

/**
 * Return uk_alloc compatible interface for allocpool.
 * With this interface, uk_malloc(), uk_free(), etc. can
 * be used with the pool.
 *
 * @param p
 *  Pointer to memory pool.
 * @return
 *  Pointer to uk_alloc interface of given pool.
 */
struct uk_alloc *uk_allocpool2ukalloc(struct uk_allocpool *p);

/**
 * Return the number of current available (free) objects.
 *
 * @param p
 *  Pointer to memory pool.
 * @return
 *  Number of free objects in the pool.
 */
unsigned int uk_allocpool_availcount(struct uk_allocpool *p);

/**
 * Return the maximum number of objects that can be allocated at any point in
 * time. This is the pools capacity.
 *
 * @param p
 *   Pointer to memory pool.
 * @return
 *   Maximum number of objects allocated from the pool.
 */
unsigned int uk_allocpool_maxcount(struct uk_allocpool *p);

/**
 * Return the size of an object.
 *
 * @param p
 *  Pointer to memory pool.
 * @return
 *  Size of an object.
 */
__sz uk_allocpool_objlen(struct uk_allocpool *p);

/**
 * Check whether an address is an object slot of the pool's arena.
 *
 * An address qualifies only if it points at the start of an object
 * slot: at or after the first slot (the arena starts after the pool
 * header and its padding), fully inside the arena, aligned to the
 * object alignment and on the object stride. In particular, addresses
 * inside the pool header or between two slots are rejected. This is
 * the check the CONFIG_LIBUKALLOCPOOL_SANITY path asserts on returned
 * objects; callers can also use it as a cheap pre-free guard.
 * [Ticket 4ca1128fb3]
 *
 * @param p
 *  Pointer to memory pool.
 * @param obj
 *  Address to check.
 * @return
 *  - true: obj is an object slot of this pool's arena.
 *  - false: obj is not.
 */
bool uk_allocpool_obj_in_arena(struct uk_allocpool *p, const void *obj);

/**
 * Get one object from a pool.
 * HINT: It is recommended to use this call instead of uk_malloc() whenever
 *       feasible. This call is avoiding indirections.
 *
 * @param p
 *  Pointer to memory pool.
 * @return
 *  - (NULL): No more free objects available.
 *  - Pointer to object.
 */
void *uk_allocpool_take(struct uk_allocpool *p);

/**
 * Get multiple objects from a pool.
 *
 * @param p
 *  Pointer to memory pool.
 * @param obj
 *  Pointer to array that will be filled with pointers of
 *  allocated objects from the pool.
 * @param count
 *  Maximum number of objects that should be taken from the pool.
 * @return
 *  Number of successfully allocated objects on the given array.
 */
unsigned int uk_allocpool_take_batch(struct uk_allocpool *p, void *obj[],
				     unsigned int count);

/**
 * Return one object back to a pool.
 * HINT: It is recommended to use this call instead of uk_free() whenever
 *       feasible. This call is avoiding indirections.
 *
 * @param p
 *  Pointer to memory pool.
 * @param obj
 *  Pointer to object that should be returned.
 */
void uk_allocpool_return(struct uk_allocpool *p, void *obj);

/**
 * Return multiple objects to a pool.
 * On a foreign CPU the whole batch is staged on the ingress list
 * under one lock acquisition; the owner drain picks the batch up as
 * one unit. [Ticket 4ca1128fb3]
 *
 * @param p
 *  Pointer to memory pool.
 * @param obj
 *  Pointer to array that with pointers of objects that
 *  should be returned.
 * @param count
 *  Number of objects that are on the array.
 */
void uk_allocpool_return_batch(struct uk_allocpool *p, void *obj[],
			       unsigned int count);

/**
 * Bind a pool to the CPU that will run the queue using it. Steady-state
 * object retrieval must happen on that CPU; returns from other CPUs
 * remain safe because they are staged for the owner.
 * Note: binding to an offline CPU starves the pool (nothing drains the
 * cross-CPU ingress list), so `cpu` must be an online CPU index.
 * QUIESCE REQUIREMENT [Ticket 4ca1128fb3]: re-binding is only safe
 * when no other CPU is concurrently taking from or returning to the
 * pool. owner_id is read without a lock on the take() fast path and on
 * the foreign-return path; changing it under an in-flight owner takes()
 * lets two CPUs mutate the same lock-free free list. Bind the owner at
 * queue setup, before the queue's poller and its peers start using the
 * pool. The CONFIG_LIBUKALLOCPOOL_SANITY owner assert on take() catches
 * the resulting split-brain only when an object is taken between the
 * re-bind and the old owner noticing.
 *
 * @param p
 *  Pointer to memory pool.
 * @param cpu
 *  CPU index that will own the pool.
 * @return
 *  - 0: Success.
 */
int uk_allocpool_set_owner(struct uk_allocpool *p, unsigned int cpu);

/**
 * Return the CPU index currently bound as owner of the pool
 * (always 0 on non-SMP builds).
 *
 * @param p
 *  Pointer to memory pool.
 * @return
 *  Owner CPU index.
 */
unsigned int uk_allocpool_owner(struct uk_allocpool *p);

#ifdef __cplusplus
}
#endif

#endif /* __LIBUKALLOCPOOL_H__ */
