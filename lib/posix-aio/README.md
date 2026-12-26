# posix-aio: Linux native AIO (`io_setup` family)

Implements the Linux kernel asynchronous I/O syscalls that
`lib/syscall_shim` otherwise stubs out with `ENOSYS`:

| syscall        | provided as |
|----------------|-------------|
| `io_setup`     | `io_setup-2`     |
| `io_destroy`   | `io_destroy-1`   |
| `io_submit`    | `io_submit-3`    |
| `io_getevents` | `io_getevents-5` |
| `io_cancel`    | `io_cancel-2`    |

The library exists because the nginx epoll start-up path
(`ngx_epoll_aio_init`) logs `io_setup() failed (38: Function not
implemented)` and aborts worker start-up without it, and because
nginx's `aio on;` file transfer method drives `io_submit(PREAD/PWRITE)`
with `IOCB_FLAG_RESFD` eventfd notification and an `io_getevents()`
drain from the eventfd handler. [Ticket 5c8d6c3f46]

## Semantics

- `io_submit()` executes each operation synchronously against the
  descriptor's backing file (ukfile open-file description or the
  vfscore legacy shim), then queues the `io_event` completion on the
  context ring for `io_getevents()` and signals the completion eventfd
  when `IOCB_FLAG_RESFD` is set. Submission blocks while the ring is
  full, exactly like Linux; completions are delivered in submission
  order.
- `io_getevents()` copies up to `nr` events and waits until `min_nr`
  are available or the `timeout` expires (`NULL` waits forever).
  `min_nr == 0` is a non-blocking drain.
- Context ids start at 1; `CONFIG_LIBPOSIX_AIO_MAX_CONTEXTS` bounds the
  number of live contexts and `CONFIG_LIBPOSIX_AIO_MAX_EVENTS` the
  largest accepted per-context event count. As on Linux, `io_setup()`
  requires `*ctxp` to be initialized to 0 (`-EINVAL` otherwise).
- Contexts are reference-counted: a concurrent `io_destroy()` while
  another thread waits in `io_getevents()`/`io_submit()` on the same
  context unwinds that waiter (`!ctx->live`) without freeing the memory
  underneath it.

## Documented deviations from Linux

- `IOCB_CMD_POLL` reports the current readiness level of the events
  requested through the `aio_buf` poll(2) mask immediately instead of
  completing asynchronously on a state change. It is accepted rather
  than rejected so epoll-style polling callers can start up; bits
  outside `POLLIN`/`POLLPRI`/`POLLOUT`/`POLLERR`/`POLLHUP` fail with
  `-EINVAL` inside the event. The returned mask may additionally set
  `POLLRDNORM` / `POLLRDBAND` / `POLLWRNORM` / `POLLWRBAND`, as on
  Linux.
- `io_cancel()` always returns `-EINVAL`: with synchronous submits no
  iocb is ever in flight, which is the Linux response for an unknown
  iocb.
- `IOCB_CMD_PREADV` / `IOCB_CMD_PWRITEV` and `RWF_*` flags are not
  implemented (the calling applications never issue them).
- Operations never overlap execution, so an application expecting true
  submit/execute pipelining sees serialized I/O but the same
  observable event stream.

## Configuration and tests

The library is opt-in (`default n`). `CONFIG_LIBPOSIX_AIO_TEST=y`
registers an in-tree `lib/uktest` suite
(`tests/test_posix_aio.c`) covering argument validation, PREAD/PWRITE
round-trips against an in-memory seekable file, ring wrap-around and
ring-full blocking, timeouts, `RESFD` eventfd notification, POLL
completions, the nginx `ngx_epoll_aio_init` start-up pattern and a
multi-threaded shared-context soak.