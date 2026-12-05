/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * lib/posix-aio: Linux native asynchronous I/O (io_setup family).
 *
 * The syscall-shim only provides ENOSYS stubs for the kernel AIO family,
 * which aborts the nginx epoll start-up path (ngx_epoll_aio_init logs
 * EMERG and unwinds when io_setup() fails) and blocks its file-AIO
 * read/write method. This library implements the five syscalls on top of
 * the POSIX file layers (ukfile open-file descriptions and the vfscore
 * legacy shim), so those applications work unmodified.
 *
 * Semantics versus Linux (documented deviations, [Ticket 5c8d6c3f46]):
 *  - Operations are executed synchronously inside io_submit(); their
 *    io_event completions are then queued on the context ring and
 *    delivered by io_getevents(), with optional IOCB_FLAG_RESFD eventfd
 *    notification. Submission therefore never overlaps execution, which
 *    keeps the implementation free of worker threads and matches the
 *    observable contract for single-issuer callers such as nginx.
 *  - IOCB_CMD_POLL reports the current readiness level of the file
 *    immediately instead of completing asynchronously on a state
 *    change; it is accepted (not rejected) so epoll-style polling
 *    callers can start up.
 *  - io_cancel() always fails with -EINVAL: with synchronous submits
 *    there is never an in-flight iocb to cancel, which is exactly the
 *    Linux response for an iocb that is not found.
 *  - IOCB_CMD_PREADV/PWRITEV/FSYNC-range extensions and RWF_* flags are
 *    not implemented (the nginx port never issues them).
 *
 * Locking: the context table is a spinlocked slot array; each context
 * has a mutex guarding its completion ring and a generation of wait
 * queues. Contexts are reference-counted so that a context blocked in
 * io_getevents()/io_submit() cannot be freed underneath its waiter by a
 * concurrent io_destroy() on another CPU. Syscall context only: no
 * routine here may be called from IRQ context.
 */

#include <uk/config.h>

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

#include <uk/alloc.h>
#include <uk/arch/spinlock.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/file.h>
#include <uk/mutex.h>
#include <uk/plat/time.h>
#include <uk/posix-aio.h>
#include <uk/posix-fd.h>
#include <uk/posix-fdio.h>
#include <uk/posix-fdtab.h>
#include <uk/print.h>
#include <uk/syscall.h>
#include <uk/wait.h>

#if CONFIG_LIBVFSCORE
#include <vfscore/file.h>
#include <vfscore/syscalls.h>
#endif /* CONFIG_LIBVFSCORE */

#define UK_AIO_NR_SLOTS CONFIG_LIBPOSIX_AIO_MAX_CONTEXTS
#define UK_AIO_MAX_EVENTS CONFIG_LIBPOSIX_AIO_MAX_EVENTS

struct uk_aio_ctx {
	struct uk_mutex lock;	/* protects the fields below */
	struct uk_waitq work;	/* completions ready or context killed */
	struct uk_waitq space;	/* completion-ring space freed */
	unsigned int nr_events; /* ring capacity (completion slots) */
	unsigned int head;	/* ring consumption cursor */
	unsigned int nready;	/* events queued for io_getevents */
	unsigned int nused;	/* reserved + ready slots */
	bool live;		/* false after io_destroy */
	unsigned int refs;	/* protected by uk_aio_slots_lock */
	struct uk_alloc *a;	/* allocator used; immutable once published */
	struct uk_aio_event *ring;
};

static struct uk_aio_ctx *uk_aio_slots[UK_AIO_NR_SLOTS];
static __spinlock uk_aio_slots_lock = UKARCH_SPINLOCK_INITIALIZER();

/* Take a safe reference to the context `ctx_id` resolves to.
 * @return  context pointer with a reference held, or NULL when invalid
 */
static struct uk_aio_ctx *uk_aio_ctx_get(aio_context_t ctx_id)
{
	struct uk_aio_ctx *ctx = NULL;

	if (ctx_id == 0 || ctx_id > UK_AIO_NR_SLOTS)
		return NULL;

	ukarch_spin_lock(&uk_aio_slots_lock);
	ctx = uk_aio_slots[ctx_id - 1];
	if (ctx)
		ctx->refs++;
	ukarch_spin_unlock(&uk_aio_slots_lock);

	return ctx;
}

/* Drop a reference taken with uk_aio_ctx_get(); frees the context on the
 * last reference (after it has been destroyed and no waiter is left).
 */
static void uk_aio_ctx_put(struct uk_aio_ctx *ctx)
{
	struct uk_aio_event *ring = NULL;
	bool freeme = false;

	ukarch_spin_lock(&uk_aio_slots_lock);
	UK_ASSERT(ctx->refs > 0);
	if (--ctx->refs == 0) {
		UK_ASSERT(!ctx->live);
		ring = ctx->ring;
		freeme = true;
	}
	ukarch_spin_unlock(&uk_aio_slots_lock);

	if (freeme) {
		uk_free(ctx->a, ring);
		uk_free(ctx->a, ctx);
	}
}

UK_SYSCALL_R_DEFINE(int, io_setup, unsigned int, nr_events, aio_context_t *,
		    ctxp)
{
	struct uk_aio_ctx *ctx;
	struct uk_alloc *a = uk_alloc_get_default();
	unsigned int i;

	if (!ctxp)
		return -EFAULT;
	/* Linux requires *ctxp to be initialized to 0 before the call;
	 * a non-zero value means the caller forgot to reset a reused
	 * variable and would silently leak the previous slot.
	 * [Ticket 8a428c9cdd]
	 */
	if (*ctxp != 0)
		return -EINVAL;
	if (nr_events == 0)
		return -EINVAL;
	if (nr_events > UK_AIO_MAX_EVENTS)
		return -EAGAIN; /* Linux reports EAGAIN over the limit */

	ctx = uk_malloc(a, sizeof(*ctx));
	if (!ctx)
		return -ENOMEM;
	ctx->ring = uk_calloc(a, nr_events, sizeof(*ctx->ring));
	if (!ctx->ring) {
		uk_free(a, ctx);
		return -ENOMEM;
	}

	uk_mutex_init(&ctx->lock);
	uk_waitq_init(&ctx->work);
	uk_waitq_init(&ctx->space);
	ctx->nr_events = nr_events;
	ctx->head = 0;
	ctx->nready = 0;
	ctx->nused = 0;
	ctx->live = true;
	ctx->refs = 1;
	/* Remember the allocating allocator: the default can be cut over
	 * (uk_alloc_set_default()) or unregistered (uk_alloc_unregister())
	 * while the context is alive, and uk_free() through the wrong
	 * allocator corrupts the heap that owns the object.
	 * [Ticket 8a428c9cdd]
	 */
	ctx->a = a;

	ukarch_spin_lock(&uk_aio_slots_lock);
	for (i = 0; i < UK_AIO_NR_SLOTS; i++) {
		if (!uk_aio_slots[i]) {
			uk_aio_slots[i] = ctx;
			break;
		}
	}
	ukarch_spin_unlock(&uk_aio_slots_lock);
	if (i == UK_AIO_NR_SLOTS) {
		uk_free(a, ctx->ring);
		uk_free(a, ctx);
		return -EAGAIN;
	}

	/* Context ids start at 1: 0 is reserved as the no-context value */
	*ctxp = (aio_context_t)i + 1;
	return 0;
}

UK_SYSCALL_R_DEFINE(int, io_destroy, aio_context_t, ctx_id)
{
	struct uk_aio_ctx *ctx;

	if (ctx_id == 0 || ctx_id > UK_AIO_NR_SLOTS)
		return -EINVAL;

	/* Lookup and unlink under one acquisition of the slots lock:
	 * exactly one CPU can take the slot, so exactly one CPU owns
	 * the creation reference and drops it. A caller that finds the
	 * slot already NULL reports -EINVAL, as Linux does for a
	 * destroyed context.
	 *
	 * The lookup used to go through uk_aio_ctx_get(): two CPUs
	 * racing in io_destroy() on the same ctx_id then both passed
	 * the lookup before either dropped anything, and each dropped
	 * the creation reference. With refs = 1 + 2 and four puts, the
	 * extra decrements underflowed the count, freed the context
	 * while the second destroyer was still putting it, and touched
	 * the freed object (asserts and allocator metadata) afterwards.
	 * [Ticket 8a428c9cdd]
	 */
	ukarch_spin_lock(&uk_aio_slots_lock);
	ctx = uk_aio_slots[ctx_id - 1];
	if (ctx)
		uk_aio_slots[ctx_id - 1] = NULL;
	ukarch_spin_unlock(&uk_aio_slots_lock);
	if (!ctx)
		return -EINVAL;

	/* Kill the context. In-flight operations cannot exist (submits
	 * complete before returning); waiters observe !ctx->live and
	 * unwind. References taken by in-flight syscalls before the
	 * unlink keep the context alive until their owners drop them.
	 */
	uk_mutex_lock(&ctx->lock);
	ctx->live = false;
	uk_waitq_wake_up(&ctx->work);
	uk_waitq_wake_up(&ctx->space);
	uk_mutex_unlock(&ctx->lock);

	uk_aio_ctx_put(ctx); /* creation reference, owned by the unlinker */
	return 0;
}

/* Execute one iocb synchronously.
 * @return  operation result (bytes, mask or status), or -errno
 */
static int64_t uk_aio_exec(const struct uk_aio_iocb *cb)
{
	union uk_shim_file sf;
	void *buf;
	size_t nbytes;
	/* ssize_t, not int: pread/pwrite completions above 2 GiB must
	 * reach the io_event in full; an int here truncated the low 32
	 * bits and sign-extended them into the int64_t result.
	 * [Ticket 8a428c9cdd]
	 */
	ssize_t r;

	buf = (void *)(uintptr_t)cb->aio_buf;
	nbytes = (size_t)cb->aio_nbytes;

	switch (cb->aio_lio_opcode) {
	case UK_AIO_CMD_PREAD:
	case UK_AIO_CMD_PWRITE:
		if (cb->aio_nbytes > (uint64_t)LONG_MAX || cb->aio_offset < 0)
			return -EINVAL;
		switch (uk_fdtab_shim_get((int)cb->aio_fildes, &sf)) {
		case UK_SHIM_OFILE:
			r = (cb->aio_lio_opcode == UK_AIO_CMD_PREAD)
				? uk_sys_pread(sf.ofile, buf, nbytes,
					       (off_t)cb->aio_offset)
				: uk_sys_pwrite(sf.ofile, buf, nbytes,
						(off_t)cb->aio_offset);
			uk_ofile_release(sf.ofile);
			return r;
#if CONFIG_LIBVFSCORE
		case UK_SHIM_LEGACY:
			r = (cb->aio_lio_opcode == UK_AIO_CMD_PREAD)
				? vfscore_pread64(sf.vfile, buf, nbytes,
						  (off_t)cb->aio_offset)
				: vfscore_pwrite64(sf.vfile, buf, nbytes,
						   (off_t)cb->aio_offset);
			fdrop(sf.vfile);
			return r;
#endif /* CONFIG_LIBVFSCORE */
		default:
			return -EBADF;
		}

	case UK_AIO_CMD_FSYNC:
	case UK_AIO_CMD_FDSYNC:
		switch (uk_fdtab_shim_get((int)cb->aio_fildes, &sf)) {
		case UK_SHIM_OFILE:
			r = (cb->aio_lio_opcode == UK_AIO_CMD_FSYNC)
				? uk_sys_fsync(sf.ofile)
				: uk_sys_fdatasync(sf.ofile);
			uk_ofile_release(sf.ofile);
			return r;
#if CONFIG_LIBVFSCORE
		case UK_SHIM_LEGACY:
			/* vfscore_fsync returns positive error codes */
			r = -vfscore_fsync(sf.vfile);
			fdrop(sf.vfile);
			return r;
#endif /* CONFIG_LIBVFSCORE */
		default:
			return -EBADF;
		}

	case UK_AIO_CMD_POLL: {
		/* Linux uses iocb.aio_buf as the poll(2) event mask and
		 * reports only the level of the requested events. Bits
		 * outside POLLIN/POLLPRI/POLLOUT/POLLERR/POLLHUP are
		 * rejected (POLLNVAL is never requestable).
		 * [Ticket 8a428c9cdd]
		 */
		uint32_t mask = (uint32_t)cb->aio_buf;
		uk_pollevent req = 0;

		if (mask & ~(UK_AIO_POLLIN | UK_AIO_POLLPRI | UK_AIO_POLLOUT |
			     UK_AIO_POLLERR | UK_AIO_POLLHUP))
			return -EINVAL;
		if (mask & UK_AIO_POLLIN)
			req |= UKFD_POLLIN;
		if (mask & UK_AIO_POLLPRI)
			req |= EPOLLPRI;
		if (mask & UK_AIO_POLLOUT)
			req |= UKFD_POLLOUT;
		req |= mask & (UK_AIO_POLLERR | UK_AIO_POLLHUP);

		switch (uk_fdtab_shim_get((int)cb->aio_fildes, &sf)) {
		case UK_SHIM_OFILE:
			r = uk_file_poll_immediate(sf.ofile->file, req);
			uk_ofile_release(sf.ofile);
			return r;
#if CONFIG_LIBVFSCORE
		case UK_SHIM_LEGACY:
			/* vfscore files report constant readiness */
			fdrop(sf.vfile);
			return (UKFD_POLLIN | UKFD_POLLOUT) & req;
#endif /* CONFIG_LIBVFSCORE */
		default:
			return -EBADF;
		}
	}

	case UK_AIO_CMD_NOOP:
		return 0;

	default:
		/* PREADV/PWRITEV and unknown opcodes are not supported */
		return -EINVAL;
	}
}

/* Best-effort eventfd notification for IOCB_FLAG_RESFD completions; the
 * kernel ignores write errors here as well. File descriptor 0 is an
 * ordinary descriptor: a caller that sets IOCB_FLAG_RESFD with
 * aio_resfd == 0 asked to be notified on it, exactly as on Linux, so
 * there is no resfd == 0 bail-out. [Ticket 8a428c9cdd]
 */
static void uk_aio_signal_resfd(unsigned int resfd)
{
	uint64_t one = 1;
	union uk_shim_file sf;

	switch (uk_fdtab_shim_get((int)resfd, &sf)) {
	case UK_SHIM_OFILE:
		(void)uk_sys_pwrite(sf.ofile, &one, sizeof(one), 0);
		uk_ofile_release(sf.ofile);
		break;
#if CONFIG_LIBVFSCORE
	case UK_SHIM_LEGACY:
		(void)vfscore_pwrite64(sf.vfile, &one, sizeof(one), 0);
		fdrop(sf.vfile);
		break;
#endif /* CONFIG_LIBVFSCORE */
	default:
		break;
	}
}

UK_SYSCALL_R_DEFINE(long, io_submit, aio_context_t, ctx_id, long, nr,
		    struct uk_aio_iocb *const *, iocbpp)
{
	struct uk_aio_ctx *ctx;
	struct uk_aio_iocb cb;
	struct uk_aio_event ev;
	long i;

	if (nr < 0)
		return -EINVAL;

	ctx = uk_aio_ctx_get(ctx_id);
	if (!ctx)
		return -EINVAL;

	if (nr == 0) {
		uk_aio_ctx_put(ctx);
		return 0;
	}
	if (!iocbpp) {
		uk_aio_ctx_put(ctx);
		return -EFAULT;
	}

	/* Validate all iocb pointers up front like Linux, so a bad
	 * pointer submits nothing.
	 */
	for (i = 0; i < nr; i++) {
		if (!iocbpp[i]) {
			uk_aio_ctx_put(ctx);
			return -EFAULT;
		}
	}

	for (i = 0; i < nr; i++) {
		struct uk_aio_iocb *user_cb = iocbpp[i];

		/* Snapshot the caller's iocb so it may recycle the buffer
		 * right after io_submit() returns, as on Linux.
		 */
		cb = *user_cb;

		/* Reserve a completion slot. The ring-full wait runs
		 * with the context mutex dropped: io_getevents() has to
		 * be able to take it to make room. The _locked variant
		 * evaluates the ring-state condition under the queue
		 * lock and the context mutex together and drops and
		 * re-acquires the mutex around the sleep, so the check
		 * and the enqueue on the wait queue are atomic: the
		 * plain uk_waitq_wait_event() read ctx->nused/live with
		 * no lock held at all, a data race against the
		 * producers, and relied on the sleep loop happening to
		 * re-check in time. [Ticket 8a428c9cdd]
		 */
		uk_mutex_lock(&ctx->lock);
		while (ctx->live && ctx->nused >= ctx->nr_events) {
			uk_waitq_wait_event_locked(
			    &ctx->space,
			    ctx->nused < ctx->nr_events || !ctx->live,
			    uk_mutex_lock, uk_mutex_unlock, &ctx->lock);
		}
		if (!ctx->live) {
			uk_mutex_unlock(&ctx->lock);
			break;
		}
		ctx->nused++;
		uk_mutex_unlock(&ctx->lock);

		ev.data = cb.aio_data;
		ev.obj = (uint64_t)(uintptr_t)user_cb;
		ev.res = uk_aio_exec(&cb);
		ev.res2 = 0;

		uk_mutex_lock(&ctx->lock);
		if (!ctx->live) {
			/* Destroyed during execution: drop the event, as
			 * io_destroy() cancels pending operations.
			 */
			ctx->nused--;
			uk_mutex_unlock(&ctx->lock);
			break;
		}
		ctx->ring[(ctx->head + ctx->nready) % ctx->nr_events] = ev;
		ctx->nready++;
		uk_waitq_wake_up(&ctx->work);
		uk_mutex_unlock(&ctx->lock);

		if (cb.aio_flags & UK_AIO_FLAG_RESFD)
			uk_aio_signal_resfd(cb.aio_resfd);
	}

	uk_aio_ctx_put(ctx);
	/* Linux returns the number of submissions accepted; a killed
	 * context with nothing accepted reports EAGAIN like a full one.
	 */
	return (i > 0) ? i : -EAGAIN;
}

/* Convert a relative timeout into an absolute monotonic deadline.
 * @return  0 on success (deadline 0 means "wait forever"), -EINVAL on a
 *          malformed timespec
 */
static int uk_aio_deadline(const struct timespec *ts, __nsec *deadline)
{
	__nsec now, ns;

	if (!ts) {
		*deadline = 0;
		return 0;
	}
	if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L)
		return -EINVAL;
	if ((unsigned long long)ts->tv_sec > (~0UL / UKARCH_NSEC_PER_SEC)) {
		*deadline = ~0UL;
		return 0;
	}
	ns = (__nsec)ts->tv_sec * UKARCH_NSEC_PER_SEC + (__nsec)ts->tv_nsec;
	now = ukplat_monotonic_clock();
	*deadline = (ns > ~0UL - now) ? ~0UL : now + ns;
	if (*deadline == 0)
		*deadline = 1; /* 0 encodes an infinite deadline */
	return 0;
}

UK_SYSCALL_R_DEFINE(long, io_getevents, aio_context_t, ctx_id, long, min_nr,
		    long, nr, struct uk_aio_event *, events, struct timespec *,
		    timeout)
{
	struct uk_aio_ctx *ctx;
	__nsec deadline;
	long got = 0;
	bool timedout = false;
	bool live;
	int t;

	if (min_nr < 0 || nr < 0 || min_nr > nr)
		return -EINVAL;

	ctx = uk_aio_ctx_get(ctx_id);
	if (!ctx)
		return -EINVAL;

	if (nr > 0 && !events) {
		uk_aio_ctx_put(ctx);
		return -EFAULT;
	}
	if (nr == 0) {
		uk_aio_ctx_put(ctx);
		return 0;
	}

	t = uk_aio_deadline(timeout, &deadline);
	if (unlikely(t < 0)) {
		uk_aio_ctx_put(ctx);
		return t;
	}

	uk_mutex_lock(&ctx->lock);
	for (;;) {
		bool woke_space = false;

		while (got < nr && ctx->nready > 0) {
			events[got++] = ctx->ring[ctx->head];
			ctx->head = (ctx->head + 1) % ctx->nr_events;
			ctx->nready--;
			ctx->nused--;
			woke_space = true;
		}
		if (woke_space)
			uk_waitq_wake_up(&ctx->space);

		if (got >= min_nr || !ctx->live || timedout)
			break;

		/* Sleep with the mutex dropped so that io_submit()
		 * can queue completions meanwhile; the _locked variant
		 * evaluates the ring-state condition under the queue
		 * lock and the context mutex together, instead of
		 * against no lock at all as the plain
		 * uk_waitq_wait_event_deadline() did.
		 * [Ticket 8a428c9cdd]
		 */
		t = uk_waitq_wait_event_deadline_locked(
		    &ctx->work, ctx->nready > 0 || !ctx->live, deadline,
		    uk_mutex_lock, uk_mutex_unlock, &ctx->lock);
		if (t)
			timedout = true;
	}
	live = ctx->live;
	uk_mutex_unlock(&ctx->lock);
	uk_aio_ctx_put(ctx);

	/* A killed context reports errors on top of what was copied, as
	 * Linux delivers EIO events through the queue.
	 */
	return (got > 0 || live) ? got : -EINVAL;
}

UK_SYSCALL_R_DEFINE(int, io_cancel, aio_context_t, ctx_id, struct uk_aio_iocb *,
		    iocb, struct uk_aio_event *, result)
{
	struct uk_aio_ctx *ctx;

	/* Silence unused-parameter warnings: nothing can be in flight. */
	(void)iocb;
	(void)result;

	ctx = uk_aio_ctx_get(ctx_id);
	if (!ctx)
		return -EINVAL;
	uk_aio_ctx_put(ctx);

	/* Submits complete synchronously, so the iocb is never found in
	 * flight: -EINVAL is the Linux response for an unknown iocb.
	 */
	return -EINVAL;
}
