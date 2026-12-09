/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 *
 * Minimal C11 <stdatomic.h> for the unikraft kernel, which builds with
 * -nostdinc and provides no stdatomic.h. Implemented entirely on the GCC/
 * clang __atomic builtins. Exposes exactly the surface mimalloc uses:
 * the memory_order enumerators, atomic_store/load/exchange/compare_exchange/
 * fetch_* (+_explicit) function-like macros, atomic_init, and atomic_flag.
 * The _Atomic type qualifier itself is a compiler builtin (C11) and needs
 * no header support. [Ticket 26eb5c4d50]
 */
#ifndef __UK_COMPAT_STDATOMIC_H__
#define __UK_COMPAT_STDATOMIC_H__

#if !defined(__GNUC__) && !defined(__clang__)
#error "unikraft stdatomic.h shim requires GCC or clang __atomic builtins"
#endif

typedef enum memory_order {
	memory_order_relaxed = __ATOMIC_RELAXED,
	memory_order_consume = __ATOMIC_CONSUME,
	memory_order_acquire = __ATOMIC_ACQUIRE,
	memory_order_release = __ATOMIC_RELEASE,
	memory_order_acq_rel = __ATOMIC_ACQ_REL,
	memory_order_seq_cst = __ATOMIC_SEQ_CST
} memory_order;

#define atomic_init(p, v)			__atomic_store_n((p), (v), __ATOMIC_RELAXED)

#define atomic_load(p)				__atomic_load_n((p), __ATOMIC_SEQ_CST)
#define atomic_load_explicit(p, mo)		__atomic_load_n((p), (mo))

#define atomic_store(p, v)			__atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define atomic_store_explicit(p, v, mo)		__atomic_store_n((p), (v), (mo))

#define atomic_exchange(p, v)			__atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define atomic_exchange_explicit(p, v, mo)	__atomic_exchange_n((p), (v), (mo))

#define atomic_compare_exchange_weak(p, e, d) 	__atomic_compare_exchange_n((p), (e), (d), 1, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
#define atomic_compare_exchange_weak_explicit(p, e, d, ms, mf) 	__atomic_compare_exchange_n((p), (e), (d), 1, (ms), (mf))

#define atomic_compare_exchange_strong(p, e, d) 	__atomic_compare_exchange_n((p), (e), (d), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
#define atomic_compare_exchange_strong_explicit(p, e, d, ms, mf) 	__atomic_compare_exchange_n((p), (e), (d), 0, (ms), (mf))

#define atomic_fetch_add(p, v)			__atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_add_explicit(p, v, mo)	__atomic_fetch_add((p), (v), (mo))
#define atomic_fetch_sub(p, v)			__atomic_fetch_sub((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_sub_explicit(p, v, mo)	__atomic_fetch_sub((p), (v), (mo))
#define atomic_fetch_or(p, v)			__atomic_fetch_or((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_or_explicit(p, v, mo)	__atomic_fetch_or((p), (v), (mo))
#define atomic_fetch_and(p, v)			__atomic_fetch_and((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_and_explicit(p, v, mo)	__atomic_fetch_and((p), (v), (mo))
#define atomic_fetch_xor(p, v)			__atomic_fetch_xor((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_xor_explicit(p, v, mo)	__atomic_fetch_xor((p), (v), (mo))

#define atomic_thread_fence(mo)			__atomic_thread_fence(mo)
#define atomic_signal_fence(mo)			__atomic_signal_fence(mo)

typedef struct atomic_flag { volatile int val; } atomic_flag;
#define ATOMIC_FLAG_INIT			{ 0 }
#define atomic_flag_test_and_set(p) 	__atomic_exchange_n(&(p)->val, 1, __ATOMIC_SEQ_CST)
#define atomic_flag_test_and_set_explicit(p, mo) 	__atomic_exchange_n(&(p)->val, 1, (mo))
#define atomic_flag_clear(p)			__atomic_store_n(&(p)->val, 0, __ATOMIC_SEQ_CST)
#define atomic_flag_clear_explicit(p, mo)	__atomic_store_n(&(p)->val, 0, (mo))

#endif /* __UK_COMPAT_STDATOMIC_H__ */
