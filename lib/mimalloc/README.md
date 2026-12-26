# libmimalloc: mimalloc general heap for unikraft [Ticket 26eb5c4d50]

This library integrates [microsoft/mimalloc](https://github.com/microsoft/mimalloc)
as the default `uk_alloc` small-object heap, layered on top of the early
boot heap (`ukallocbbuddy`).

## Vendored upstream

* Project: mimalloc, library mode (no libc override).
* Tag: `v2.5.5` (commit `20b6189728baa066d555ab39982275c861b27994`, 2026-11-30).
* Import: `mimalloc/` contains upstream `src/`, `include/` and `LICENSE`
  only; build scaffolding (CMake, test/, bin/, azure pipelines) is pruned.
  Sources are otherwise byte-identical to upstream apart from the patch
  series below. Do **not** reformat them: upstream formatting is kept so
  the diff against a fresh checkout stays reviewable.

### Patch series (`patches/`)

Apply with `patch -p1` against a pristine `v2.5.5` checkout; they are the
only modifications to the vendored tree:

1. `0001-prim-add-unikraft-platform.patch` - add the `MI_UNIKRAFT`
   branch to `src/prim/prim.c` platform selection.
2. `0002-prim-add-unikraft-implementation.patch` - new
   `src/prim/unikraft/prim.c`: the whole OS seam. Memory comes from the
   early heap through `_uk_mimalloc_segment_alloc()` (page-granular,
   eagerly committed physical RAM); commit is trivial, decommit/reset/
   protect/huge-pages return `ENOTSUP` (mimalloc degrades gracefully);
   stderr maps to `uk_pr_err`; no env, no process accounting.
3. `0003-atomic-unikraft-pthreads-pause-sleep.patch` - `MI_USE_PTHREADS=0`
   under `MI_UNIKRAFT` (no pthread.h in the kernel), `mi_atomic_yield()`
   via the `pause` instruction (`-mno-sse` builds), `mi_sleep0()` without
   `sleep(3)`.
4. `0004-internal-popcount-without-libgcc.patch` - `mi_popcount()` uses
   the generic fallback: the kernel link has no libgcc (`__popcountdi2`).
5. `0005-alloc-no-realpath-on-unikraft.patch` - `mi_heap_realpath()`
   stubbed: no libc `realpath()` in the kernel.
6. `0006-alloc-posix-no-getenv-on-unikraft.patch` - `mi_dupenv_s()`
   stubbed: no libc environment.

## unikraft build glue (not upstream)

* `mi_lib.c` - single-TU build of the library through upstream's
  amalgamated `src/static.c`.
* `uk_compat.h` - force-included (`-include`) before any mimalloc
  header: nolibc gaps (`INTPTR_MAX`/`SIZE_MAX`/`uintmax_t`/`wchar_t`)
  and the thread-id hook (`MI_PRIM_THREAD_ID()` -> TLS-cached monotonic
  ids; unikraft recycles TLS areas, so a TLS address is not a valid
  unique id).
* `compat/include/stdatomic.h` - kernel shim over `__atomic` builtins
  (`-nostdinc` builds have no `stdatomic.h`).
* `Makefile.uk` - key flags: `-DMI_UNIKRAFT=1 -DMI_SECURE=0 -DMI_DEBUG=0`
  and `-DMI_SEGMENT_SHIFT=22` (4 MiB segments = order-10 buddy chunks,
  pulled from the early heap on demand; the v2.5.5 default 32 MiB cannot
  be served by a physically-backed boot heap, and 4 MiB is the minimum
  the commit-mask layout allows).

## Frontend contract (`ukmimalloc.c`, `include/uk/mimalloc.h`)

* Object path (`uk_malloc`/`free`/`realloc`/`calloc`/`memalign<=16`):
  served by mimalloc per-thread heaps with a 16-byte tier header
  (magic + size + tier) so `free()` can route without an IRQ test.
* `uk_palloc`/`pfree`/`pmaxalloc`/`pavailmem`/`addmem` and above-natural
  alignment: forwarded to the early heap, unchanged semantics.
* ISRs must not touch the default allocator: use
  `uk_mimalloc_isr_malloc()` (early heap) and `uk_mimalloc_isr_free()`
  (defers mimalloc-tier frees to the next thread-context frontend op
  through a lock-free ring - the seed of the Phase 1.4 remote-free ring).
* `uk_mimalloc_switch_default()` is called by ukboot after TLS/auxstack
  setup; `heap_init()` itself is untouched, the early heap remains the
  plat allocator.

## Known gaps

* Thread exit does not reclaim the thread's mimalloc heap (needs a
  uk_thread exit hook - Phase 1.1c).
* Segments are pulled from the early heap on demand but never returned
  (no decommit in a physical-memory unikernel); growth is monotonic.
* `uk_alloc_canary_check()` cannot inspect tagged mimalloc pointers; the
  frontend has its own canary under `CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY`.