/* SPDX-License-Identifier: BSD-3-Clause */
/*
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

#ifndef __UKALLOCBBUDDY_H__
#define __UKALLOCBBUDDY_H__

#include <uk/alloc.h>

#ifdef __cplusplus
extern "C" {
#endif

struct uk_alloc *uk_allocbbuddy_init(void *base, size_t len);

/*
 * Same as uk_allocbbuddy_init(). Every bbuddy instance now takes an
 * internal lock with interrupts off on every allocation operation, so
 * an instance may serve several cores. Keep this entry point for
 * source compatibility. [Ticket 5bec1639dc]
 */
struct uk_alloc *uk_allocbbuddy_init_shared(void *base, size_t len);

/*
 * Report the address domain an existing instance can hand out: the
 * total bytes across every region added to it, and its lowest address
 * through `base`. Returns 0 if `a` is not a bbuddy allocator. For the
 * default heap - a single contiguous region - this is exactly the span
 * the allocator serves. Takes the allocator lock: a diagnostic and
 * test entry point, not an allocation fast path. [Ticket 178]
 */
/*
 * Install a grow hook called on the ENOMEM path of allocations from
 * this instance, with the allocator lock dropped and interrupts
 * enabled. The hook is expected to map fresh memory and extend the
 * instance over it (uk_alloc_addmem) before returning 0, upon which the
 * failed allocation is retried once. `num_pages` names the request
 * that missed, so the hook can grow enough to cover it. Set exactly
 * once at boot, before
 * other CPUs allocate; the fields are read lock-free. Returns -EINVAL
 * if `a` is not a bbuddy allocator. [Ticket 5761806920]
 */
int uk_allocbbuddy_set_grow(struct uk_alloc *a,
			    int (*grow)(void *ctx, unsigned long num_pages),
			    void *ctx);

__sz uk_allocbbuddy_domain(struct uk_alloc *a, __uptr *base);

#ifdef __cplusplus
}
#endif

#endif /* __UKALLOCBBUDDY_H__ */
