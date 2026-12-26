/* ----------------------------------------------------------------------------
Copyright (c) 2018-2026, Microsoft Research, Daan Leijen
This is free software; you can redistribute it and/or modify it under the
terms of the MIT license. A copy of the license can be found in the file
"LICENSE" at the root of this distribution.
-----------------------------------------------------------------------------*/

/* unikraft kernel prim, added for the unikraft port [Ticket 26eb5c4d50]
 *
 * This is included from `src/prim/prim.c` when building inside unikraft
 * (MI_UNIKRAFT). All OS memory is served by the early heap (bbuddy)
 * through the uk_mimalloc segment seams: every allocation is eagerly
 * committed physical memory, so commit is trivial, and decommit/reset/
 * protect are not supported (mimalloc falls back to memset and keeps
 * segments alive). There is no process/thread lifecycle hook beyond
 * what ukboot provides, hence MI_PRIM_HAS_PROCESS_ATTACH.
 */

#include "mimalloc.h"
#include "mimalloc/internal.h"
#include "mimalloc/prim.h"

#include <errno.h>
#include <string.h>

#include <uk/config.h>
#include <uk/mimalloc.h>
#include <uk/plat/time.h>
#include <uk/print.h>

#define MI_PRIM_HAS_PROCESS_ATTACH  1

void _mi_prim_mem_init(mi_os_mem_config_t* config) {
  _mi_memzero(config, sizeof(*config));
  config->page_size           = 4096;              /* __PAGE_SIZE */
  config->large_page_size     = 0;                 /* not exposed */
  config->alloc_granularity   = 4096;
  config->virtual_address_bits= 48;                /* x86-64 canonical */
  config->has_overcommit      = false;             /* all memory is real */
  config->has_partial_free    = true;              /* buddy frees any range */
  config->has_virtual_reserve = false;             /* no unbacked mappings */
}

int _mi_prim_alloc(void* hint_addr, size_t size, size_t try_alignment,
                   bool commit, bool allow_large,
                   bool* is_large, bool* is_zero, void** addr) {
  MI_UNUSED(hint_addr);
  MI_UNUSED(allow_large);
  *is_large = false;
  *is_zero  = false;
  if (!commit)
    return ENOTSUP;              /* lazy commit is not supported here */
  void* p = _uk_mimalloc_segment_alloc(size, try_alignment);
  if (p == NULL)
    return ENOMEM;
  *addr = p;
  return 0;
}

int _mi_prim_free(void* addr, size_t size ) {
  _uk_mimalloc_segment_free(addr, size);
  return 0;
}

int _mi_prim_commit(void* addr, size_t size, bool* is_zero) {
  MI_UNUSED(addr); MI_UNUSED(size);
  *is_zero = false;              /* served memory is never fresh-zero */
  return 0;
}

int _mi_prim_decommit(void* addr, size_t size, bool* needs_recommit) {
  MI_UNUSED(addr); MI_UNUSED(size);
  *needs_recommit = true;
  return ENOTSUP;                /* we never hand memory back to the OS */
}

int _mi_prim_reset(void* addr, size_t size, bool eager) {
  MI_UNUSED(addr); MI_UNUSED(size); MI_UNUSED(eager);
  return ENOTSUP;                /* no page reset: memset fallback in use */
}

int _mi_prim_reuse(void* addr, size_t size) {
  MI_UNUSED(addr); MI_UNUSED(size);
  return 0;
}

int _mi_prim_protect(void* addr, size_t size, bool protect) {
  MI_UNUSED(addr); MI_UNUSED(size); MI_UNUSED(protect);
  return ENOTSUP;                /* guard pages: MI_SECURE=0 build */
}

int _mi_prim_alloc_huge_os_pages(void* hint_addr, size_t size, int numa_node,
                                 bool* is_zero, void** addr) {
  MI_UNUSED(hint_addr); MI_UNUSED(size); MI_UNUSED(numa_node);
  MI_UNUSED(is_zero); MI_UNUSED(addr);
  return ENOTSUP;                /* no 1 GiB pages in the unikernel */
}

size_t _mi_prim_numa_node(void) {
  return 0;
}

size_t _mi_prim_numa_node_count(void) {
  return 1;
}

mi_msecs_t _mi_prim_clock_now(void) {
  return (mi_msecs_t)(ukplat_monotonic_clock() / 1000000LL);
}

void _mi_prim_process_info(mi_process_info_t* pinfo) {
  _mi_memzero(pinfo, sizeof(*pinfo));  /* no process accounting */
}

void _mi_prim_out_stderr(const char* msg) {
  uk_pr_err("mimalloc: %s", msg);
}

int _mi_prim_getenv(const char* name, char* result, size_t result_size) {
  MI_UNUSED(name); MI_UNUSED(result); MI_UNUSED(result_size);
  return 0;                      /* not found: no env in the unikernel */
}

bool _mi_prim_is_elevated(void) {
  return false;
}

bool _mi_prim_random_buf(void* buf, size_t buf_len) {
  /* Weak-but-cheap stream: splitmix64 seeded from the thread ids and
   * the boot-relative clock. mimalloc only uses this to seed its per
   * thread randoms; there is no CSPRNG in the kernel path.
   * [Ticket 26eb5c4d50] */
  static uint64_t state;
  uint8_t* out = (uint8_t*)buf;
  if (state == 0) {
    uint64_t seed = (uint64_t)uk_mimalloc_thread_id() ^
                    ((uint64_t)ukplat_monotonic_clock() * 0x9E3779B97F4A7C15ULL);
    state = (seed != 0) ? seed : 0x9E3779B97F4A7C15ULL;
  }
  while (buf_len > 0) {
    uint64_t z = __atomic_fetch_add(&state, 0x9E3779B97F4A7C15ULL,
                                    __ATOMIC_RELAXED)
                 + 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z = z ^ (z >> 31);
    size_t n = (buf_len < sizeof(z)) ? buf_len : sizeof(z);
    memcpy(out, &z, n);
    out += n; buf_len -= n;
  }
  return true;
}

void _mi_prim_thread_init_auto_done(void) {
  /* no-op: thread-done is not hooked in the first landing; dead
   * threads leave their heaps abandoned until Phase 1.1c wires a
   * uk_thread exit hook. [Ticket 26eb5c4d50] */
}

void _mi_prim_thread_done_auto_done(void) {
}

void _mi_prim_thread_associate_default_heap(mi_heap_t* heap) {
  MI_UNUSED(heap);
}
