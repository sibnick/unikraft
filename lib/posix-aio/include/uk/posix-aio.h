/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
/*
 * Kernel-internal definitions for lib/posix-aio: the Linux native AIO
 * ABI structs (linux/aio_abi.h layout) and the provided syscall entry
 * points, shared between the implementation and its test suite.
 * [Ticket 5c8d6c3f46]
 */

#ifndef __UK_POSIX_AIO_H__
#define __UK_POSIX_AIO_H__

#include <stdint.h>
#include <stddef.h>

typedef uint64_t aio_context_t;

/* linux/aio_abi.h: IOCB_CMD_* */
enum uk_aio_cmd {
	UK_AIO_CMD_PREAD = 0,
	UK_AIO_CMD_PWRITE = 1,
	UK_AIO_CMD_FSYNC = 2,
	UK_AIO_CMD_FDSYNC = 3,
	UK_AIO_CMD_POLL = 5,
	UK_AIO_CMD_NOOP = 6,
};

/* linux/aio_abi.h: iocb.aio_flags */
#define UK_AIO_FLAG_RESFD (1U << 0)

/*
 * Mirror of struct iocb from linux/aio_abi.h (little-endian layout,
 * 64 bytes). The kernel and the calling application must agree on this
 * byte layout; it is frozen ABI and must not be changed.
 */
struct uk_aio_iocb {
	uint64_t aio_data;
	uint32_t aio_key;
	uint32_t aio_rw_flags;
	uint16_t aio_lio_opcode;
	int16_t aio_reqprio;
	uint32_t aio_fildes;
	uint64_t aio_buf;
	uint64_t aio_nbytes;
	int64_t aio_offset;
	uint64_t aio_reserved2;
	uint32_t aio_flags;
	uint32_t aio_resfd;
};

typedef char
    __uk_aio_iocb_size_check[(sizeof(struct uk_aio_iocb) == 64) ? 1 : -1];

/* Mirror of struct io_event from linux/aio_abi.h (32 bytes). */
struct uk_aio_event {
	uint64_t data;
	uint64_t obj;
	int64_t res;
	int64_t res2;
};

typedef char
    __uk_aio_event_size_check[(sizeof(struct uk_aio_event) == 32) ? 1 : -1];

/* linux/aio_abi.h POLL result / poll(2) readiness bits (bit-compatible
 * with the uk_pollq event space used by uk_file_poll_immediate()). */
#define UK_AIO_POLLIN 0x0001
#define UK_AIO_POLLPRI 0x0002
#define UK_AIO_POLLOUT 0x0004
#define UK_AIO_POLLERR 0x0008
#define UK_AIO_POLLHUP 0x0010

/* Syscall entry is through lib/syscall_shim: call uk_syscall_r_static(
 * __NR_io_setup, ...) for raw -errno results, or the libc wrappers.
 */

#endif /* __UK_POSIX_AIO_H__ */
