/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Unit tests for lib/posix-aio: context lifecycle and argument
 * validation, synchronous PREAD/PWRITE round-trips against an in-memory
 * ukfile, completion-ring ordering and wrap-around, ring-full submit
 * blocking, io_getevents() timeouts, IOCB_FLAG_RESFD eventfd
 * notification, POLL completions, the nginx ngx_epoll_aio_init start-up
 * pattern, a multi-threaded shared-context soak, and the ABI-conformance
 * and concurrent io_destroy() regression cases of [Ticket 8a428c9cdd].
 *
 * Syscalls are invoked through the syscall-shim static dispatch macros
 * (uk_syscall_r<N>_<name>()) so results are the raw -errno values of
 * the provided handlers. Threaded cases use bare
 * scheduler threads (uk_sched_thread_create) like lib/posix-futex, so
 * the suite does not require a libc with pthreads.
 * [Ticket 5c8d6c3f46]
 */

#include <uk/config.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <uk/alloc.h>
#include <uk/cpumask.h>
#include <uk/essentials.h>
#include <uk/file.h>
#include <uk/file/nops.h>
#include <uk/plat/time.h>
#include <uk/posix-aio.h>
#include <uk/posix-fd.h>
#include <uk/posix-fdtab.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>
#include <uk/thread.h>

#if CONFIG_LIBPOSIX_EVENTFD
#include <sys/eventfd.h>
#endif /* CONFIG_LIBPOSIX_EVENTFD */

#define TRF_LEN 8192
#define GET_TS_SEC 5

/*
 * In-memory seekable test file
 */

struct test_ramfile {
	struct uk_file f;
	struct uk_file_state fstate;
	uk_file_refcnt frefcnt;
	char buf[TRF_LEN];
	size_t len;
};

static struct test_ramfile *trf_of(const struct uk_file *f)
{
	return (struct test_ramfile *)(uintptr_t)f->node;
}

static ssize_t trf_read(const struct uk_file *f, const struct iovec *iov,
			size_t iovcnt, size_t off, long flags __unused)
{
	struct test_ramfile *tf = trf_of(f);
	size_t copied = 0;
	size_t i, n;

	if (off >= tf->len)
		return 0; /* EOF */
	for (i = 0; i < iovcnt && off + copied < tf->len; i++) {
		n = iov[i].iov_len;
		if (n > tf->len - off - copied)
			n = tf->len - off - copied;
		memcpy(iov[i].iov_base, tf->buf + off + copied, n);
		copied += n;
	}
	return (ssize_t)copied;
}

static ssize_t trf_write(const struct uk_file *f, const struct iovec *iov,
			 size_t iovcnt, size_t off, long flags __unused)
{
	struct test_ramfile *tf = trf_of(f);
	size_t total = 0, end, i;

	for (i = 0; i < iovcnt; i++)
		total += iov[i].iov_len;
	if (off + total > TRF_LEN)
		return -EFBIG;
	end = off;
	for (i = 0; i < iovcnt; i++) {
		memcpy(tf->buf + end, iov[i].iov_base, iov[i].iov_len);
		end += iov[i].iov_len;
	}
	if (end > tf->len)
		tf->len = end;
	return (ssize_t)total;
}

static int trf_ctl(const struct uk_file *f, int fam, int req, uintptr_t arg1,
		   uintptr_t arg2, uintptr_t arg3)
{
	if (fam == UKFILE_CTL_FILE && req == UKFILE_CTL_FILE_SYNC)
		return 0;
	return uk_file_nop_ctl(f, fam, req, arg1, arg2, arg3);
}

static const struct uk_file_ops trf_ops = {
    .read = trf_read,
    .write = trf_write,
    .mem = uk_file_nop_mem,
    .getstat = uk_file_nop_getstat,
    .setstat = uk_file_nop_setstat,
    .ctl = trf_ctl,
};

static void trf_release(const struct uk_file *f, int what __unused)
{
	uk_free(uk_alloc_get_default(), trf_of(f));
}

/* Create a test ram file and return a descriptor for it */
static int trf_open(void)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct test_ramfile *tf;
	const struct uk_file *f;
	int fd;

	tf = uk_malloc(a, sizeof(*tf));
	if (!tf)
		return -ENOMEM;
	tf->fstate = UK_FILE_STATE_INIT_VALUE(tf->fstate);
	tf->frefcnt = UK_FILE_REFCNT_INIT_VALUE(tf->frefcnt);
	tf->len = 0;
	tf->f = (struct uk_file){
	    .node = tf,
	    .refcnt = &tf->frefcnt,
	    .state = &tf->fstate,
	    .ops = &trf_ops,
	    ._release = trf_release,
	};

	f = &tf->f; /* the reference below carries the creation ref */
	fd = uk_fdtab_open(f, O_RDWR);
	uk_file_release(f);
	return fd;
}

/*
 * AIO helpers: raw -errno results through the syscall shim
 */

static long aio_setup(unsigned int nr_events, aio_context_t *ctxp)
{
	return uk_syscall_r2_io_setup(nr_events, (long)(uintptr_t)ctxp);
}

static long aio_destroy(aio_context_t ctx)
{
	return uk_syscall_r1_io_destroy(ctx);
}

static long aio_submit(aio_context_t ctx, long nr,
		       struct uk_aio_iocb *const *iocbpp)
{
	return uk_syscall_r3_io_submit(ctx, nr, (long)(uintptr_t)iocbpp);
}

static long aio_getevents(aio_context_t ctx, long min_nr, long nr,
			  struct uk_aio_event *events, struct timespec *ts)
{
	return uk_syscall_r5_io_getevents(
	    ctx, min_nr, nr, (long)(uintptr_t)events, (long)(uintptr_t)ts);
}

static long aio_cancel(aio_context_t ctx, struct uk_aio_iocb *iocb,
		       struct uk_aio_event *result)
{
	return uk_syscall_r3_io_cancel(ctx, (long)(uintptr_t)iocb,
				       (long)(uintptr_t)result);
}

static void mkcb(struct uk_aio_iocb *cb, uint16_t op, int fd, void *buf,
		 size_t nbytes, int64_t off)
{
	memset(cb, 0, sizeof(*cb));
	cb->aio_lio_opcode = op;
	cb->aio_fildes = (uint32_t)fd;
	cb->aio_buf = (uint64_t)(uintptr_t)buf;
	cb->aio_nbytes = (uint64_t)nbytes;
	cb->aio_offset = off;
}

/* Submit one iocb; returns the submit rc */
static long submit1(aio_context_t ctx, struct uk_aio_iocb *cb)
{
	return aio_submit(ctx, 1, &cb);
}

/* Wait for one completion with a generous deadline; returns the number
 * of events delivered (1) or a negative errno
 */
static long wait1(aio_context_t ctx, struct uk_aio_event *ev)
{
	struct timespec ts = {GET_TS_SEC, 0};

	return aio_getevents(ctx, 1, 1, ev, &ts);
}

#if CONFIG_LIBPOSIX_EVENTFD
/* nolibc ships no eventfd(3) wrapper; call the provided syscall */
static long aio_eventfd(unsigned int initval, int flags)
{
	return uk_syscall_r2_eventfd2(initval, flags);
}
#endif /* CONFIG_LIBPOSIX_EVENTFD */

/* Join like lib/posix-futex: busy-yield until the thread exited */
static void wait_thread(struct uk_thread *t)
{
	while (!uk_thread_is_exited(t))
		uk_sched_yield();
}

/*
 * Tests
 */

UK_TESTCASE(posix_aio, test_arg_validation)
{
	aio_context_t ctx = 0;
	struct uk_aio_iocb cb;
	struct uk_aio_iocb *cbp = &cb;
	struct uk_aio_event ev;
	struct timespec bad = {-1, 0};

	/* io_setup argument checks */
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(0, &ctx), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(
	    aio_setup(CONFIG_LIBPOSIX_AIO_MAX_EVENTS + 1, &ctx), -EAGAIN);
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(1, NULL), -EFAULT);

	/* No context has been created: everything must report EINVAL */
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(0), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(
	    aio_destroy(CONFIG_LIBPOSIX_AIO_MAX_CONTEXTS + 1), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_submit(1, 1, NULL), -EINVAL);
	mkcb(&cb, UK_AIO_CMD_NOOP, 0, NULL, 0, 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_submit(1, 1, &cbp), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_submit(1, -1, &cbp), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(1, -1, 1, &ev, NULL), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(1, 2, 1, &ev, NULL), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(1, 1, 1, NULL, NULL), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(1, 0, 0, &ev, NULL), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_cancel(1, &cb, &ev), -EINVAL);

	/* A negative timespec is rejected */
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(ctx, 1, 1, &ev, &bad), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), -EINVAL);
}

UK_TESTCASE(posix_aio, test_lifecycle_rw)
{
	aio_context_t ctx = 0;
	struct uk_aio_iocb cb;
	struct uk_aio_event ev;
	char wbuf[1024], rbuf[512];
	unsigned int i;
	int fd;

	for (i = 0; i < sizeof(wbuf); i++)
		wbuf[i] = (char)(i * 7 + 3);

	fd = trf_open();
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(8, &ctx), 0);

	/* PWRITE then read the data back at an offset */
	mkcb(&cb, UK_AIO_CMD_PWRITE, fd, wbuf, sizeof(wbuf), 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, (int64_t)sizeof(wbuf));
	UK_TEST_EXPECT_SNUM_EQ(ev.res2, 0);

	mkcb(&cb, UK_AIO_CMD_PREAD, fd, rbuf, sizeof(rbuf), 100);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, (int64_t)sizeof(rbuf));
	UK_TEST_EXPECT_BYTES_EQ(rbuf, wbuf + 100, sizeof(rbuf));

	/* Read at EOF completes with a zero-length event */
	mkcb(&cb, UK_AIO_CMD_PREAD, fd, rbuf, sizeof(rbuf), 4096);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, 0);

	/* FSYNC/FDSYNC/NOOP complete with success */
	mkcb(&cb, UK_AIO_CMD_FSYNC, fd, NULL, 0, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, 0);
	mkcb(&cb, UK_AIO_CMD_FDSYNC, fd, NULL, 0, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, 0);
	mkcb(&cb, UK_AIO_CMD_NOOP, fd, NULL, 0, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, 0);

	/* Unknown opcodes and closed descriptors fail inside the event */
	mkcb(&cb, 42, fd, wbuf, 16, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, -EINVAL);
	mkcb(&cb, UK_AIO_CMD_PREAD, 9999, wbuf, 16, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, -EBADF);
	/* ev.obj points back at the submitted iocb */
	UK_TEST_EXPECT_PTR_EQ((void *)(uintptr_t)ev.obj, &cb);

	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(ctx, 0, 1, &ev, NULL), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(close(fd), 0);
	/* io_setup() requires *ctxp == 0 and io_destroy() does not clear
	 * the caller's id: a reused variable must be rejected. */
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), -EINVAL);
	ctx = 0;
	/* PREAD onto a closed fd reports EBADF inside the event */
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);
	mkcb(&cb, UK_AIO_CMD_PREAD, 9999, wbuf, 16, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, -EBADF);
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
}

UK_TESTCASE(posix_aio, test_ring_wraparound)
{
	aio_context_t ctx = 0;
	struct uk_aio_iocb cb;
	struct uk_aio_event ev[2];
	unsigned int round;
	long r;

	/* A two-slot ring driven for ten rounds exercises head/tail wrap */
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(2, &ctx), 0);
	for (round = 0; round < 10; round++) {
		mkcb(&cb, UK_AIO_CMD_NOOP, 0, NULL, 0, (int64_t)round);
		cb.aio_data = round * 2;
		UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
		cb.aio_data = round * 2 + 1;
		UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);

		r = aio_getevents(ctx, 2, 2, ev, NULL);
		UK_TEST_EXPECT_SNUM_EQ(r, 2);
		UK_TEST_EXPECT_SNUM_EQ(ev[0].data, round * 2);
		UK_TEST_EXPECT_SNUM_EQ(ev[1].data, round * 2 + 1);
		UK_TEST_EXPECT_SNUM_EQ(ev[0].res, 0);
		UK_TEST_EXPECT_SNUM_EQ(ev[1].res, 0);
	}
	/* The ring is empty: min_nr 0 reports 0 without waiting */
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(ctx, 0, 2, ev, NULL), 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
}

UK_TESTCASE(posix_aio, test_getevents_timeout)
{
	aio_context_t ctx = 0;
	struct uk_aio_event ev;
	struct timespec ts;
	__snsec t0, dt;
	long r;

	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);

	/* Zero timeout: immediate empty report */
	ts.tv_sec = 0;
	ts.tv_nsec = 0;
	r = aio_getevents(ctx, 1, 1, &ev, &ts);
	UK_TEST_EXPECT_SNUM_EQ(r, 0);

	/* 50 ms timeout on an empty ring: 0 events, at least ~40 ms spent */
	ts.tv_sec = 0;
	ts.tv_nsec = 50000000L;
	t0 = ukplat_monotonic_clock();
	r = aio_getevents(ctx, 1, 1, &ev, &ts);
	dt = (__snsec)ukplat_monotonic_clock() - t0;
	UK_TEST_EXPECT_SNUM_EQ(r, 0);
	UK_TEST_EXPECT_SNUM_GE(dt, 40 * (UKARCH_NSEC_PER_SEC / 1000));

	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
}

static __noreturn void ring_full_submitter(void *arg)
{
	aio_context_t ctx = (aio_context_t)(uintptr_t)arg;
	struct uk_aio_iocb cb;
	int i;

	for (i = 0; i < 4; i++) {
		mkcb(&cb, UK_AIO_CMD_NOOP, 0, NULL, 0, 0);
		cb.aio_data = 100 + i;
		/* Blocks once the two-slot ring is full */
		submit1(ctx, &cb);
	}
	uk_sched_thread_exit();
}

UK_TESTCASE(posix_aio, test_submit_blocks_ring_full)
{
	aio_context_t ctx = 0;
	struct uk_aio_event ev[4];
	struct timespec ts = {GET_TS_SEC, 0};
	struct uk_thread *tid;

	/* A submitter racing a slow reaper must block, not drop events */
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(2, &ctx), 0);
	tid = uk_sched_thread_create(uk_sched_current(), ring_full_submitter,
				     (void *)(uintptr_t)ctx, "aio_submit");
	UK_TEST_EXPECT_NOT_NULL(tid);

	/* The submitter fills the ring and blocks; the reaper gets all
	 * four events in submission order.
	 */
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(ctx, 2, 2, ev, &ts), 2);
	UK_TEST_EXPECT_SNUM_EQ(aio_getevents(ctx, 2, 2, ev, &ts), 2);
	UK_TEST_EXPECT_SNUM_EQ(ev[0].data, 102);
	UK_TEST_EXPECT_SNUM_EQ(ev[1].data, 103);
	wait_thread(tid);
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
}

#if CONFIG_LIBPOSIX_EVENTFD

UK_TESTCASE(posix_aio, test_resfd_eventfd)
{
	aio_context_t ctx = 0;
	struct uk_aio_iocb cb;
	struct uk_aio_event ev;
	uint64_t counter = 0;
	char data[64];
	unsigned int i;
	long r;
	int efd, fd;

	for (i = 0; i < sizeof(data); i++)
		data[i] = (char)i;

	fd = trf_open();
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	efd = aio_eventfd(0, 0);
	UK_TEST_EXPECT_SNUM_GE(efd, 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);

	/* A RESFD completion signals the eventfd exactly once */
	mkcb(&cb, UK_AIO_CMD_PWRITE, fd, data, sizeof(data), 0);
	cb.aio_flags = UK_AIO_FLAG_RESFD;
	cb.aio_resfd = (uint32_t)efd;
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);

	UK_TEST_EXPECT_SNUM_EQ(read(efd, &counter, sizeof(counter)),
			       (ssize_t)sizeof(counter));
	UK_TEST_EXPECT_SNUM_EQ((long long)counter, 1);

	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, (int64_t)sizeof(data));

	/* wait1 already consumed the completion */
	r = aio_getevents(ctx, 0, 4, &ev, NULL);
	UK_TEST_EXPECT_SNUM_EQ(r, 0);

	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
	UK_TEST_EXPECT_SNUM_EQ(close(efd), 0);
	UK_TEST_EXPECT_SNUM_EQ(close(fd), 0);
}

UK_TESTCASE(posix_aio, test_poll_completion)
{
	aio_context_t ctx = 0;
	struct uk_aio_iocb cb;
	struct uk_aio_event ev;
	uint64_t val = 1;
	int efd;

	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);
	efd = aio_eventfd(0, 0);
	UK_TEST_EXPECT_SNUM_GE(efd, 0);

	/* Empty eventfd: writable only */
	mkcb(&cb, UK_AIO_CMD_POLL, efd, NULL, 0, 0);
	cb.aio_buf = UK_AIO_POLLIN | UK_AIO_POLLOUT; /* poll both ways */
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_ZERO(ev.res & UK_AIO_POLLIN);
	UK_TEST_EXPECT_NOT_ZERO(ev.res & UK_AIO_POLLOUT);

	/* Signaled eventfd: readable now */
	UK_TEST_EXPECT_SNUM_EQ(write(efd, &val, sizeof(val)),
			       (ssize_t)sizeof(val));
	mkcb(&cb, UK_AIO_CMD_POLL, efd, NULL, 0, 0);
	cb.aio_buf = UK_AIO_POLLIN | UK_AIO_POLLOUT; /* poll both ways */
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_NOT_ZERO(ev.res & UK_AIO_POLLIN);

	/* Drain the counter: no longer readable */
	UK_TEST_EXPECT_SNUM_EQ(read(efd, &val, sizeof(val)),
			       (ssize_t)sizeof(val));
	mkcb(&cb, UK_AIO_CMD_POLL, efd, NULL, 0, 0);
	cb.aio_buf = UK_AIO_POLLIN | UK_AIO_POLLOUT; /* poll both ways */
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_ZERO(ev.res & UK_AIO_POLLIN);

	/* POLL on a closed descriptor fails inside the event */
	mkcb(&cb, UK_AIO_CMD_POLL, 9999, NULL, 0, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, -EBADF);

	UK_TEST_EXPECT_SNUM_EQ(close(efd), 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
}

/*
 * Reproduce the ngx_epoll_aio_init() start-up sequence of nginx 1.15+
 * (eventfd, FIONBIO omitted as orthogonal, io_setup, then the first
 * file-AIO read with RESFD) followed by the io_getevents drain the
 * eventfd handler performs.
 */
UK_TESTCASE(posix_aio, test_nginx_epoll_aio_pattern)
{
	aio_context_t aio_ctx = 0;
	struct uk_aio_iocb cb;
	struct uk_aio_iocb *cbp = &cb;
	struct uk_aio_event ev[8];
	struct timespec drain_ts = {0, 0};
	uint64_t notify = 0;
	char wbuf[4096], rbuf[4096];
	unsigned int i;
	long r;
	int efd, fd;

	for (i = 0; i < sizeof(wbuf); i++)
		wbuf[i] = (char)(i ^ 0x5a);

	/* Seed the ram file with a 4 KiB "static asset" */
	fd = trf_open();
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	{
		aio_context_t seed_ctx = 0;

		UK_TEST_EXPECT_SNUM_EQ(aio_setup(1, &seed_ctx), 0);
		mkcb(&cb, UK_AIO_CMD_PWRITE, fd, wbuf, sizeof(wbuf), 0);
		UK_TEST_EXPECT_SNUM_EQ(submit1(seed_ctx, &cb), 1);
		UK_TEST_EXPECT_SNUM_EQ(wait1(seed_ctx, &ev[0]), 1);
		UK_TEST_EXPECT_SNUM_EQ(ev[0].res, 4096);
		UK_TEST_EXPECT_SNUM_EQ(aio_destroy(seed_ctx), 0);
	}

	/* ngx_epoll_aio_init: eventfd(0,0) then io_setup(aio_requests) */
	efd = aio_eventfd(0, 0);
	UK_TEST_EXPECT_SNUM_GE(efd, 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(64, &aio_ctx), 0);

	/* ngx_file_aio_read: io_submit(PREAD, IOCB_FLAG_RESFD) */
	mkcb(&cb, UK_AIO_CMD_PREAD, fd, rbuf, sizeof(rbuf), 0);
	cb.aio_flags = UK_AIO_FLAG_RESFD;
	cb.aio_resfd = (uint32_t)efd;
	UK_TEST_EXPECT_SNUM_EQ(submit1(aio_ctx, &cb), 1);

	/* nginx reads the eventfd, then io_getevents(ctx, 0, ...) drains */
	UK_TEST_EXPECT_SNUM_EQ(read(efd, &notify, sizeof(notify)),
			       (ssize_t)sizeof(notify));
	r = aio_getevents(aio_ctx, 0, 8, ev, &drain_ts);
	UK_TEST_EXPECT_SNUM_EQ(r, 1);
	UK_TEST_EXPECT_SNUM_EQ(ev[0].res, 4096);
	for (i = 0; i < sizeof(rbuf); i++)
		if (rbuf[i] != (char)(i ^ 0x5a))
			break;
	UK_TEST_EXPECT_SNUM_EQ(i, sizeof(rbuf));

	/* Worker exit: io_destroy(ctx) then close(eventfd) */
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(aio_ctx), 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_submit(aio_ctx, 1, &cbp), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(close(efd), 0);
	UK_TEST_EXPECT_SNUM_EQ(close(fd), 0);
}

#endif /* CONFIG_LIBPOSIX_EVENTFD */

/*
 * Multi-threaded shared-context soak
 */

#define SOAK_THREADS 4
#define SOAK_ITERS 10
#define SOAK_CHUNK 64

struct soak_arg {
	aio_context_t ctx;
	int fd;
	unsigned int idx;
	int rc;
};

static __noreturn void soak_worker(void *arg)
{
	struct soak_arg *sa = arg;
	struct uk_aio_iocb cb;
	unsigned int i;
	char buf[SOAK_CHUNK];

	memset(buf, (int)sa->idx + 1, sizeof(buf));
	for (i = 0; i < SOAK_ITERS; i++) {
		mkcb(&cb, UK_AIO_CMD_PWRITE, sa->fd, buf, sizeof(buf),
		     (int64_t)i * SOAK_CHUNK);
		cb.aio_data = (uint64_t)sa->idx * 1000 + i;
		if (submit1(sa->ctx, &cb) != 1) {
			sa->rc = -1;
			uk_sched_thread_exit();
		}
		mkcb(&cb, UK_AIO_CMD_PREAD, sa->fd, buf, sizeof(buf),
		     (int64_t)i * SOAK_CHUNK);
		cb.aio_data = (uint64_t)sa->idx * 1000 + SOAK_ITERS + i;
		if (submit1(sa->ctx, &cb) != 1) {
			sa->rc = -2;
			uk_sched_thread_exit();
		}
	}
	sa->rc = 0;
	uk_sched_thread_exit();
}

UK_TESTCASE(posix_aio, test_shared_context_smp)
{
	aio_context_t ctx = 0;
	struct uk_aio_event ev[SOAK_THREADS * 2 * SOAK_ITERS];
	struct timespec ts = {10, 0};
	struct uk_thread *tid[SOAK_THREADS];
	struct soak_arg args[SOAK_THREADS];
	unsigned int i, seen[SOAK_THREADS] = {0};
	long r;

	UK_TEST_EXPECT_SNUM_EQ(aio_setup(SOAK_THREADS * 2 * SOAK_ITERS, &ctx),
			       0);

	for (i = 0; i < SOAK_THREADS; i++) {
		args[i].ctx = ctx;
		args[i].idx = (unsigned int)i;
		args[i].rc = -99;
		args[i].fd = trf_open();
		UK_TEST_EXPECT_SNUM_GE(args[i].fd, 0);
		tid[i] = uk_sched_thread_create(uk_sched_current(), soak_worker,
						&args[i], "aio_soak");
		UK_TEST_EXPECT_NOT_NULL(tid[i]);
	}
	for (i = 0; i < SOAK_THREADS; i++)
		wait_thread(tid[i]);
	for (i = 0; i < SOAK_THREADS; i++)
		UK_TEST_EXPECT_SNUM_EQ(args[i].rc, 0);

	/* Every submit must have produced exactly one event with a
	 * complete result; no completion may be lost by the shared ring.
	 */
	r = aio_getevents(ctx, SOAK_THREADS * 2 * SOAK_ITERS,
			  SOAK_THREADS * 2 * SOAK_ITERS, ev, &ts);
	UK_TEST_EXPECT_SNUM_EQ(r, SOAK_THREADS * 2 * SOAK_ITERS);
	for (i = 0; i < (unsigned int)r; i++) {
		unsigned int idx = (unsigned int)(ev[i].data / 1000);
		UK_TEST_EXPECT_SNUM_EQ(ev[i].res, SOAK_CHUNK);
		UK_TEST_EXPECT_SNUM_LT(idx, SOAK_THREADS);
		if (idx < SOAK_THREADS)
			seen[idx]++;
	}
	for (i = 0; i < SOAK_THREADS; i++)
		UK_TEST_EXPECT_SNUM_EQ(seen[i], 2 * SOAK_ITERS);

	for (i = 0; i < SOAK_THREADS; i++)
		UK_TEST_EXPECT_SNUM_EQ(close(args[i].fd), 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
}

/*
 * ABI conformance regression cases for [Ticket 8a428c9cdd]: io_setup()
 * requires *ctxp == 0, IOCB_CMD_POLL honors the aio_buf mask, and an
 * IOCB_FLAG_RESFD completion signals descriptor 0.
 */
UK_TESTCASE(posix_aio, test_abi_nits)
{
	aio_context_t ctx = 0;
	struct uk_aio_iocb cb;
	struct uk_aio_event ev;
	int fd;

	fd = trf_open();
	UK_TEST_EXPECT_SNUM_GE(fd, 0);

	/* A pre-set *ctxp is rejected and left untouched */
	ctx = 7;
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(ctx, 7);
	ctx = 0;
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);

#if CONFIG_LIBPOSIX_EVENTFD
	{
		uint64_t val = 1;
		int efd = aio_eventfd(0, 0);

		UK_TEST_EXPECT_SNUM_GE(efd, 0);
		/* Signaled eventfd: readable and writable */
		UK_TEST_EXPECT_SNUM_EQ(write(efd, &val, sizeof(val)),
				       (ssize_t)sizeof(val));
		ctx = 0;
		UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);

		/* Requesting POLLOUT only reports POLLOUT */
		mkcb(&cb, UK_AIO_CMD_POLL, efd, NULL, 0, 0);
		cb.aio_buf = UK_AIO_POLLOUT;
		UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
		UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
		UK_TEST_EXPECT_NOT_ZERO(ev.res & UK_AIO_POLLOUT);
		UK_TEST_EXPECT_ZERO(ev.res & UK_AIO_POLLIN);

		/* Requesting POLLIN only reports POLLIN */
		mkcb(&cb, UK_AIO_CMD_POLL, efd, NULL, 0, 0);
		cb.aio_buf = UK_AIO_POLLIN;
		UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
		UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
		UK_TEST_EXPECT_NOT_ZERO(ev.res & UK_AIO_POLLIN);
		UK_TEST_EXPECT_ZERO(ev.res & UK_AIO_POLLOUT);

		/* POLLNVAL (0x20) and other non-poll bits are rejected */
		mkcb(&cb, UK_AIO_CMD_POLL, efd, NULL, 0, 0);
		cb.aio_buf = UK_AIO_POLLIN | 0x20;
		UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
		UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
		UK_TEST_EXPECT_SNUM_EQ(ev.res, -EINVAL);

		/* IOCB_FLAG_RESFD with aio_resfd == 0 signals descriptor
		 * 0 (an ordinary fd): empty the descriptor table, create
		 * a fresh eventfd and make sure it lives on 0, then read
		 * the signal back from fd 0. A NOOP completes without
		 * touching any file, isolating the notification path.
		 */
		UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
		UK_TEST_EXPECT_SNUM_EQ(close(efd), 0);
		UK_TEST_EXPECT_SNUM_EQ(close(fd), 0);
		efd = aio_eventfd(0, 0);
		UK_TEST_EXPECT_SNUM_GE(efd, 0);
		UK_TEST_EXPECT_SNUM_EQ(dup2(efd, 0), 0);
		ctx = 0;
		UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);
		mkcb(&cb, UK_AIO_CMD_NOOP, 0, NULL, 0, 0);
		cb.aio_flags = UK_AIO_FLAG_RESFD;
		cb.aio_resfd = 0;
		UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
		val = 0;
		UK_TEST_EXPECT_SNUM_EQ(read(0, &val, sizeof(val)),
				       (ssize_t)sizeof(val));
		UK_TEST_EXPECT_SNUM_EQ((long long)val, 1);
		UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
		UK_TEST_EXPECT_SNUM_EQ(ev.res, 0);
		UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
		UK_TEST_EXPECT_SNUM_EQ(close(efd), 0);
		if (efd != 0)
			UK_TEST_EXPECT_SNUM_EQ(close(0), 0);
	}
#endif /* CONFIG_LIBPOSIX_EVENTFD */
#if !CONFIG_LIBPOSIX_EVENTFD
	UK_TEST_EXPECT_SNUM_EQ(close(fd), 0);
#endif /* !CONFIG_LIBPOSIX_EVENTFD */
}

/*
 * nbytes guard boundary for [Ticket 8a428c9cdd]: a 2 GiB request is
 * legal (the guard rejects only sizes above LONG_MAX) and its EOF-capped
 * completion must reach the event intact; 4 GiB is likewise accepted;
 * anything above LONG_MAX fails with -EINVAL inside the event.
 */
UK_TESTCASE(posix_aio, test_nbytes_bounds)
{
	aio_context_t ctx = 0;
	struct uk_aio_iocb cb;
	struct uk_aio_event ev;
	char wbuf[1024], rbuf[64];
	unsigned int i;
	int fd;

	for (i = 0; i < sizeof(wbuf); i++)
		wbuf[i] = (char)i;

	fd = trf_open();
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);
	mkcb(&cb, UK_AIO_CMD_PWRITE, fd, wbuf, sizeof(wbuf), 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, (int64_t)sizeof(wbuf));

	/* 2 GiB read of a 1 KiB file: accepted, EOF-capped result */
	mkcb(&cb, UK_AIO_CMD_PREAD, fd, rbuf, 0x80000000UL, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, (int64_t)sizeof(wbuf));

	/* 4 GiB write: accepted, rejected by the file as EFBIG */
	mkcb(&cb, UK_AIO_CMD_PWRITE, fd, wbuf, 0x100000000ULL, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, -EFBIG);

	/* Above LONG_MAX: rejected inside the event */
	mkcb(&cb, UK_AIO_CMD_PREAD, fd, rbuf, 1ULL << 63, 0);
	UK_TEST_EXPECT_SNUM_EQ(submit1(ctx, &cb), 1);
	UK_TEST_EXPECT_SNUM_EQ(wait1(ctx, &ev), 1);
	UK_TEST_EXPECT_SNUM_EQ(ev.res, -EINVAL);

	UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), 0);
	UK_TEST_EXPECT_SNUM_EQ(close(fd), 0);
}

#if CONFIG_HAVE_SMP

/*
 * Concurrent io_destroy() stress for [Ticket 8a428c9cdd]: DR_THREADS
 * threads pinned to distinct CPUs race io_destroy() on the same
 * ctx_id, with an extra thread racing io_getevents() on it. Before the
 * fix every destroyer passed the slot lookup and returned success, so
 * more than one winner was observable, and the doubled creation-ref
 * drop freed the context underneath the still-running losers.
 */
#define DR_THREADS 4
#define DR_ROUNDS 8

struct destroy_race_bar {
	unsigned int armed; /* __atomic builtins, like uklockstat */
	int go;		    /* release flag, __atomic builtins */
};

struct destroy_race_arg {
	aio_context_t ctx;
	struct destroy_race_bar *bar;
	int waiter; /* run io_getevents() instead of io_destroy() */
	long rc;
};

static __noreturn void destroy_race_worker(void *arg)
{
	struct destroy_race_arg *da = arg;

	__atomic_fetch_add(&da->bar->armed, 1, __ATOMIC_ACQ_REL);
	while (!__atomic_load_n(&da->bar->go, __ATOMIC_ACQUIRE))
		uk_sched_yield();
	if (da->waiter) {
		struct uk_aio_event ev;

		/* Blocks until io_destroy() kills the context */
		da->rc = aio_getevents(da->ctx, 1, 1, &ev, NULL);
	} else {
		da->rc = aio_destroy(da->ctx);
	}
	uk_sched_thread_exit();
}

UK_TESTCASE(posix_aio, test_destroy_race_smp)
{
	struct destroy_race_arg args[DR_THREADS + 1];
	struct uk_thread *tid[DR_THREADS + 1];
	struct destroy_race_bar bar;
	unsigned int online[UK_CPUMASK_BITS];
	struct uk_cpumask mask, on;
	unsigned int round, i, ncpu = 0, winners;

	uk_cpumask_online(&on);
	for (i = 0; i < UK_CPUMASK_BITS; i++)
		if (uk_cpumask_test_cpu(i, &on))
			online[ncpu++] = i;
	UK_TEST_EXPECT_NOT_ZERO(ncpu);

	for (round = 0; round < DR_ROUNDS; round++) {
		aio_context_t ctx = 0;

		UK_TEST_EXPECT_SNUM_EQ(aio_setup(4, &ctx), 0);
		bar.armed = 0;
		bar.go = 0;

		for (i = 0; i <= DR_THREADS; i++) {
			args[i].ctx = ctx;
			args[i].bar = &bar;
			args[i].waiter = (i == DR_THREADS);
			args[i].rc = -999;
			tid[i] = uk_sched_thread_create(uk_sched_current(),
							destroy_race_worker,
							&args[i], "aio_race");
			UK_TEST_EXPECT_NOT_NULL(tid[i]);
			/* Pin to a distinct online CPU (single-CPU boot
			 * keeps the race real, just serialized) */
			uk_cpumask_zero(&mask);
			uk_cpumask_set_cpu(online[i % ncpu], &mask);
			UK_TEST_EXPECT_SNUM_EQ(
			    uk_sched_thread_setaffinity(tid[i], &mask), 0);
		}
		/* Release them all at once */
		while (__atomic_load_n(&bar.armed, __ATOMIC_ACQUIRE) <=
		       DR_THREADS)
			uk_sched_yield();
		__atomic_store_n(&bar.go, 1, __ATOMIC_RELEASE);

		for (i = 0; i <= DR_THREADS; i++)
			wait_thread(tid[i]);

		/* Exactly one destroyer owns the creation reference */
		winners = 0;
		for (i = 0; i < DR_THREADS; i++)
			if (args[i].rc == 0)
				winners++;
			else
				UK_TEST_EXPECT_SNUM_EQ(args[i].rc, -EINVAL);
		UK_TEST_EXPECT_SNUM_EQ(winners, 1);
		/* The waiter saw the killed context and unwound with
		 * its reference (no use-after-free on the way out) */
		UK_TEST_EXPECT_SNUM_EQ(args[DR_THREADS].rc, -EINVAL);
		UK_TEST_EXPECT_SNUM_EQ(aio_destroy(ctx), -EINVAL);
	}
}

#endif /* CONFIG_HAVE_SMP */

uk_testsuite_register(posix_aio, NULL);
