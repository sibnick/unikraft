/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>

#include <uk/atomic.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/file/nops.h>
#include <uk/file/pollqueue.h>
#include <uk/posix-fd.h>
#include <uk/posix-fdtab.h>
#include <uk/posix-poll.h>
#include <uk/timeutil.h>
#include <uk/syscall.h>

#if CONFIG_LIBVFSCORE
#include <vfscore/file.h>
#include <vfscore/vnode.h>
#include <vfscore/eventpoll.h>
#endif /* CONFIG_LIBVFSCORE */

static const char EPOLL_VOLID[] = "epoll_vol";

/* NetKraft can link a strong inline drain hook. A guest without it
 * resolves this weak symbol to NULL and keeps the original wait path.
 *
 * [Ticket 8c5a2c4632]
 */
extern void netkraft_posix_epoll_inline_poll(void) __weak;

/* Park slice while the hook is present. The caller deadline still
 * bounds the total wait.
 */
#define NK_EPOLL_INLINE_PARK_NS 100000
#define NK_EPOLL_BUSY_POLL_NS   200000

#define EPOLL_FNAME "epollfd"
#define EPOLL_FNAME_LEN (sizeof(EPOLL_FNAME) - 1)

#define EPOLL_EVENTS \
	(UKFD_POLLIN|UKFD_POLLOUT|EPOLLRDHUP|EPOLLPRI|UKFD_POLL_ALWAYS)
#define EPOLL_OPTS (EPOLLET|EPOLLONESHOT|EPOLLWAKEUP|EPOLLEXCLUSIVE)

#define events2mask(ev) (((ev) & EPOLL_EVENTS) | UKFD_POLL_ALWAYS)

#if CONFIG_LIBVFSCORE
struct epoll_legacy {
	struct eventpoll_cb ecb;
	unsigned int mask;
	unsigned int revents;
	struct uk_list_head f_link;
};
#endif /* CONFIG_LIBVFSCORE */

struct epoll_entry {
	struct epoll_entry *next;
	struct epoll_entry *ready_next;
	unsigned char on_ready;
	const struct uk_file *epf;
#if CONFIG_LIBVFSCORE
	int legacy;
#endif /* CONFIG_LIBVFSCORE */
	int fd;
	union {
		const struct uk_file *f;
#if CONFIG_LIBVFSCORE
		struct vfscore_file *vf;
#endif /* CONFIG_LIBVFSCORE */
	};
	struct epoll_event event;
	union {
		struct {
			struct uk_poll_chain tick;
			uk_pollevent revents;
			struct uk_file_finalize_cb fin;
		};
#if CONFIG_LIBVFSCORE
		struct epoll_legacy legacy_cb;
#endif /* CONFIG_LIBVFSCORE */
	};
};
#define IS_EDGEPOLL(ent) (!!((ent)->event.events & EPOLLET))
#define IS_ONESHOT(ent)  (!!((ent)->event.events & EPOLLONESHOT))

struct epoll_alloc {
	struct uk_alloc *alloc;
	struct uk_file f;
	uk_file_refcnt frefcnt;
	struct uk_file_state fstate;
	struct epoll_entry *list;
	struct epoll_entry *inbox;
	struct epoll_entry *ready;
};

union epoll_shim_file {
	const struct uk_file *file;
	struct vfscore_file *vfile;
};

/* Ready-list support.
 *
 * The wake path must report only entries that have pending events. Two
 * structures back this:
 *   inbox: a lock-free Treiber stack. The poll callback pushes here.
 *   ready: a plain list. Only the wake path and the remove path touch it,
 *          and both hold the epoll file write lock.
 * The on_ready flag marks an entry as reachable in one of the two. It
 * stops an entry from being queued twice.
 */

static void epoll_ready_enqueue(struct epoll_alloc *al, struct epoll_entry *ent)
{
	struct epoll_entry *head;

	if (uk_compare_exchange_sync(&ent->on_ready, 0, 1) != 1)
		return;
	do {
		head = uk_load_n(&al->inbox);
		ent->ready_next = head;
	} while (!uk_compare_exchange_n(&al->inbox, &head, ent));
}

/* Move every inbox entry to the ready list. Caller holds the write lock. */
static void epoll_ready_drain(struct epoll_alloc *al)
{
	struct epoll_entry *head = uk_exchange_n(&al->inbox, NULL);
	struct epoll_entry *tail = head;

	if (!head)
		return;
	while (tail->ready_next)
		tail = tail->ready_next;
	tail->ready_next = al->ready;
	al->ready = head;
}

/* Drop ent from the ready structures. Caller holds the write lock and has
 * unregistered ent's poll tick, so no callback can re-queue ent. */
static void epoll_ready_remove(struct epoll_alloc *al, struct epoll_entry *ent)
{
	struct epoll_entry **p;

	if (!uk_load_n(&ent->on_ready))
		return;
	epoll_ready_drain(al);
	for (p = &al->ready; *p; p = &(*p)->ready_next) {
		if (*p == ent) {
			*p = ent->ready_next;
			break;
		}
	}
	uk_store_n(&ent->on_ready, 0);
	ent->ready_next = NULL;
}

static void epoll_unregister_entry(struct epoll_entry *ent)
{
#if CONFIG_LIBVFSCORE
	if (ent->legacy) {
		if (ent->legacy_cb.ecb.unregister)
			ent->legacy_cb.ecb.unregister(&ent->legacy_cb.ecb);
		uk_list_del(&ent->legacy_cb.f_link);
	} else
#endif /* CONFIG_LIBVFSCORE */
	{
		uk_file_finalizer_unregister(ent->f, &ent->fin);
		uk_pollq_unregister(&ent->f->state->pollq, &ent->tick);
		uk_file_release_weak(ent->f);
	}
}


static void epoll_event_callback(uk_pollevent set,
				 enum uk_poll_chain_op op,
				 struct uk_poll_chain *tick)
{
	if (op == UK_POLL_CHAINOP_SET) {
		struct epoll_entry *ent = __containerof(
			tick, struct epoll_entry, tick);
		struct uk_pollq *upq = (struct uk_pollq *)tick->arg;
		struct epoll_alloc *al =
			__containerof(ent->epf, struct epoll_alloc, f);
		uk_pollevent prev = uk_or(&ent->revents, set);

		if (!prev)
			epoll_ready_enqueue(al, ent);
		uk_pollq_set_n(upq, UKFD_POLLIN, IS_EDGEPOLL(ent));
		if (IS_ONESHOT(ent))
			tick->mask = 0;
	}
}


#if CONFIG_LIBVFSCORE
/* vfscore shim helpers */

static int vfs_poll(struct vfscore_file *vfd, unsigned int *revents,
		    struct eventpoll_cb *ecb)
{
	struct vnode *vnode = vfd->f_dentry->d_vnode;

	UK_ASSERT(vnode->v_op->vop_poll);
	return VOP_POLL(vnode, revents, ecb);
}

static int vfs_poll_register(struct vfscore_file *vfd, struct epoll_legacy *leg)
{
	struct epoll_entry *ent = __containerof(leg,
						struct epoll_entry, legacy_cb);
	int ret = vfs_poll(vfd, &leg->revents, &leg->ecb);

	if (unlikely(ret))
		return -ret; /* vfscore uses positive errnos */

	uk_list_add_tail(&leg->f_link, &vfd->f_ep);
	(void)uk_and(&leg->revents, leg->mask);
	if (leg->revents)
		uk_file_event_set(ent->epf, UKFD_POLLIN);
	return 0;
}
#endif /* CONFIG_LIBVFSCORE */

/* File ops */

static void epoll_release(const struct uk_file *epf, int what)
{
	struct epoll_alloc *al = __containerof(epf, struct epoll_alloc, f);

	if (what & UK_FILE_RELEASE_RES) {
		struct epoll_entry **list = (struct epoll_entry **)epf->node;
		struct epoll_entry *p = *list;

		/* Free entries */
		while (p) {
			struct epoll_entry *ent = p;

			p = p->next;
			epoll_unregister_entry(ent);
			uk_free(al->alloc, ent);
		}
	}
	if (what & UK_FILE_RELEASE_OBJ) {
		/* Free alloc */
		uk_free(al->alloc, al);
	}
}

static void epoll_entry_del(const struct uk_file *epf, struct epoll_entry **p)
{
	struct epoll_alloc *al = __containerof(epf, struct epoll_alloc, f);
	struct epoll_entry *ent = *p;

	*p = ent->next;
	epoll_unregister_entry(ent);
	epoll_ready_remove(al, ent);
	uk_free(al->alloc, ent);
}

/* CTL ops */

#if CONFIG_LIBVFSCORE
static struct epoll_entry **epoll_find(const struct uk_file *epf, int fd,
				       int legacy, union epoll_shim_file sf)
#else /* !CONFIG_LIBVFSCORE */
static struct epoll_entry **epoll_find(const struct uk_file *epf, int fd,
				       union epoll_shim_file sf)
#endif
{
	struct epoll_entry **p = (struct epoll_entry **)epf->node;

	while (*p) {
		struct epoll_entry *ent = *p;

		if (ent->fd == fd)
#if CONFIG_LIBVFSCORE
			if ((legacy == ent->legacy) &&
			    ((legacy && ent->vf == sf.vfile) ||
			     (!legacy && ent->f == sf.file)))
#else /* !CONFIG_LIBVFSCORE */
			if (ent->f == sf.file)
#endif /* !CONFIG_LIBVFSCORE */
				break;
		p = &(*p)->next;
	}
	return p;
}

static void epoll_autodel(void *arg)
{
	struct epoll_entry *ent = arg;
	const struct uk_file *epf = ent->epf;
	union epoll_shim_file sf;
	struct epoll_entry **entp;

#if CONFIG_LIBVFSCORE
	UK_ASSERT(!ent->legacy);
#endif /* CONFIG_LIBVFSCORE */

	sf.file = ent->f;
	uk_file_wlock(epf);

#if CONFIG_LIBVFSCORE
	entp = epoll_find(epf, ent->fd, 0, sf);
#else /* !CONFIG_LIBVFSCORE */
	entp = epoll_find(epf, ent->fd, sf);
#endif /* !CONFIG_LIBVFSCORE */

	if (entp) {
		uk_pr_info("Removing closed file fd:%d (@%p)\n", ent->fd, ent);
		epoll_entry_del(epf, entp);
	}
	uk_file_wunlock(epf);
}

static void epoll_register(const struct uk_file *epf, struct epoll_entry *ent,
			   int register_finalizer)
{
	const int edge = !!(ent->event.events & EPOLLET);
	uk_pollevent ev;

#if CONFIG_LIBVFSCORE
	UK_ASSERT(!ent->legacy);
#endif /* CONFIG_LIBVFSCORE */

	ev = uk_pollq_poll_register(&ent->f->state->pollq, &ent->tick, 1,
				    ent->f);
	if (register_finalizer)
		uk_file_finalizer_register(ent->f, &ent->fin);
	if (ev) {
		struct epoll_alloc *al =
			__containerof(epf, struct epoll_alloc, f);

		/* Need atomic OR since we're registered for updates */
		(void)uk_or(&ent->revents, ev);
		epoll_ready_enqueue(al, ent);
		uk_pollq_set_n(&epf->state->pollq, UKFD_POLLIN, edge);
	}
}

static int epoll_add(const struct uk_file *epf, struct epoll_entry **tail,
		     int fd, const struct uk_file *f,
		     const struct epoll_event *event)
{
	struct epoll_alloc *al = __containerof(epf, struct epoll_alloc, f);
	struct epoll_entry *ent;

	/* New entry */
	ent = uk_malloc(al->alloc, sizeof(*ent));
	if (unlikely(!ent))
		return -ENOMEM;

	uk_file_acquire_weak(f);
	*ent = (struct epoll_entry){
		.next = NULL,
		.ready_next = NULL,
		.on_ready = 0,
		.epf = epf,
#if CONFIG_LIBVFSCORE
		.legacy = 0,
#endif /* CONFIG_LIBVFSCORE */
		.fd = fd,
		.f = f,
		.event = *event,
		.tick = UK_POLL_CHAIN_CALLBACK_INITIALIZER(
			events2mask(event->events),
			epoll_event_callback,
			&epf->state->pollq
		),
		.revents = 0,
		.fin = {
			.fin = epoll_autodel,
			.arg = ent
		}
	};
	*tail = ent;
	/* Poll, register & update if needed */
	epoll_register(epf, ent, 1);
	return 0;
}

#if CONFIG_LIBVFSCORE
static int epoll_add_legacy(const struct uk_file *epf,
			    struct epoll_entry **tail,
			    int fd, struct vfscore_file *vf,
			    const struct epoll_event *event)
{
	struct epoll_alloc *al = __containerof(epf, struct epoll_alloc, f);
	struct epoll_entry *ent;
	int r;

	/* New entry */
	ent = uk_malloc(al->alloc, sizeof(*ent));
	if (unlikely(!ent))
		return -ENOMEM;

	*ent = (struct epoll_entry){
		.next = NULL,
		.legacy = 1,
		.fd = fd,
		.vf = vf,
		.event = *event,
		.legacy_cb = {
			.ecb = { .unregister = NULL, .data = NULL },
			.mask = events2mask(event->events),
			.revents = 0
		}
	};
	UK_INIT_LIST_HEAD(&ent->legacy_cb.ecb.cb_link);
	UK_INIT_LIST_HEAD(&ent->legacy_cb.f_link);
	/* Poll, register & update if needed */
	r = vfs_poll_register(vf, &ent->legacy_cb);
	if (unlikely(r)) {
		uk_free(al->alloc, ent);
		if (r == -EINVAL)
			return -EPERM;
		else
			return r;
	}

	*tail = ent;
	return 0;
}
#endif /* CONFIG_LIBVFSCORE */

static void epoll_entry_mod(const struct uk_file *epf, struct epoll_entry *ent,
			    const struct epoll_event *event)
{
#if CONFIG_LIBVFSCORE
	UK_ASSERT(!ent->legacy);
#endif /* CONFIG_LIBVFSCORE */

	uk_pollq_unregister(&ent->f->state->pollq, &ent->tick);
	ent->event = *event;
	ent->tick.mask = events2mask(event->events);
	ent->revents = 0;
	epoll_register(epf, ent, 0);

}

#if CONFIG_LIBVFSCORE
static void epoll_entry_mod_legacy(struct epoll_entry *ent,
				   const struct epoll_event *event)
{
	UK_ASSERT(ent->legacy);
	ent->legacy_cb.revents = 0;
	ent->legacy_cb.mask = events2mask(event->events);
	ent->event = *event;
	vfs_poll_register(ent->vf, &ent->legacy_cb);
}

/* vfscore shim callbacks */

/* Called by vfscore drivers to signal events to epoll */
void eventpoll_signal(struct eventpoll_cb *ecb, unsigned int revents)
{
	struct epoll_legacy *leg = __containerof(ecb, struct epoll_legacy, ecb);
	struct epoll_entry *ent = __containerof(leg,
						struct epoll_entry, legacy_cb);

	revents &= leg->mask;
	if (revents) {
		(void)uk_or(&leg->revents, revents);
		uk_file_event_set(ent->epf, UKFD_POLLIN);
	}
}

/* Called by vfscore on monitored file close */
void eventpoll_notify_close(struct vfscore_file *fp)
{
	struct uk_list_head *itr;
	struct uk_list_head *tmp;

	uk_list_for_each_safe(itr, tmp, &fp->f_ep) {
		struct epoll_legacy *leg = uk_list_entry(
			itr, struct epoll_legacy, f_link);
		struct epoll_entry *ent = __containerof(
			leg, struct epoll_entry, legacy_cb);
		union epoll_shim_file sf;
		struct epoll_entry **entp;

		UK_ASSERT(ent->legacy);
		sf.vfile = ent->vf;
		uk_file_wlock(ent->epf);
		entp = epoll_find(ent->epf, ent->fd, 1, sf);
		UK_ASSERT(*entp == ent);
		epoll_entry_del(ent->epf, entp);
		uk_file_wunlock(ent->epf);
	}
}
#endif /* CONFIG_LIBVFSCORE */

/* File creation */

struct uk_file *uk_epollfile_create(void)
{
	/* Alloc */
	struct uk_alloc *a = uk_alloc_get_default();
	struct epoll_alloc *al = uk_malloc(a, sizeof(*al));

	if (!al)
		return NULL;
	/* Set fields */
	al->alloc = a;
	al->list = NULL;
	al->inbox = NULL;
	al->ready = NULL;
	al->fstate = UK_FILE_STATE_INIT_VALUE(al->fstate);
	al->frefcnt = UK_FILE_REFCNT_INIT_VALUE(al->frefcnt);
	al->f = (struct uk_file){
		.vol = EPOLL_VOLID,
		.node = &al->list,
		.refcnt = &al->frefcnt,
		.state = &al->fstate,
		.ops = &uk_file_nops,
		._release = epoll_release
	};
	/* ret */
	return &al->f;
}

/* Internal Syscalls */

int uk_sys_epoll_create(int flags)
{
	struct uk_file *f;
	unsigned int mode;
	int ret;

	if (unlikely(flags & ~EPOLL_CLOEXEC))
		return -EINVAL;

	f = uk_epollfile_create();
	if (unlikely(!f))
		return -ENOMEM;

	mode = O_RDONLY|UKFD_O_NOSEEK;
	if (flags & EPOLL_CLOEXEC)
		mode |= O_CLOEXEC;

	ret = uk_fdtab_open_named(f, mode, EPOLL_FNAME, EPOLL_FNAME_LEN);
	uk_file_release(f);
	return ret;
}

int uk_sys_epoll_ctl(const struct uk_file *epf, int op, int fd,
		     const struct epoll_event *event)
{
	int ret = 0;
	union uk_shim_file sf;
	union epoll_shim_file esf;
	struct epoll_entry **entp;
#if CONFIG_LIBVFSCORE
	int legacy;
#endif /* CONFIG_LIBVFSCORE */

	if (unlikely(epf->vol != EPOLL_VOLID))
		return -EINVAL;

#if CONFIG_LIBVFSCORE
	legacy = uk_fdtab_shim_get(fd, &sf);
	if (unlikely(legacy < 0))
		return -EBADF;
	legacy = legacy == UK_SHIM_LEGACY;
	if (legacy)
		esf.vfile = sf.vfile;
	else
		esf.file = sf.ofile->file;
#else /* !CONFIG_LIBVFSCORE */
	ret = uk_fdtab_shim_get(fd, &sf);
	if (unlikely(ret < 0))
		return -EBADF;
	UK_ASSERT(ret == UK_SHIM_OFILE);
	esf.file = sf.ofile->file;
#endif /* !CONFIG_LIBVFSCORE */

	uk_file_wlock(epf);

#if CONFIG_LIBVFSCORE
	entp = epoll_find(epf, fd, legacy, esf);
#else /* !CONFIG_LIBVFSCORE */
	entp = epoll_find(epf, fd, esf);
#endif /* !CONFIG_LIBVFSCORE */

	switch (op) {
	case EPOLL_CTL_ADD:
		if (unlikely(!event))
			ret = -EFAULT;
		else if (unlikely(*entp))
			ret = -EEXIST;
		else
#if CONFIG_LIBVFSCORE
			if (legacy)
				ret = epoll_add_legacy(epf, entp,
						       fd, esf.vfile, event);
			else
#endif /* CONFIG_LIBVFSCORE */
				ret = epoll_add(epf, entp, fd, esf.file, event);
		break;

	case EPOLL_CTL_MOD:
		if (unlikely(!event))
			ret = -EFAULT;
		else if (unlikely(!*entp))
			ret = -ENOENT;
		else
#if CONFIG_LIBVFSCORE
			if (legacy)
				epoll_entry_mod_legacy(*entp, event);
			else
#endif /* CONFIG_LIBVFSCORE */
				epoll_entry_mod(epf, *entp, event);
		break;

	case EPOLL_CTL_DEL:
		if (unlikely(!*entp))
			ret = -ENOENT;
		else
			epoll_entry_del(epf, entp);
		break;

	default:
		ret = -EINVAL;
	}
	uk_file_wunlock(epf);

#if CONFIG_LIBVFSCORE
	if (legacy)
		fdrop(sf.vfile);
	else
#endif /* CONFIG_LIBVFSCORE */
		uk_ofile_release(sf.ofile);

	return ret;
}

int uk_sys_epoll_pwait2(const struct uk_file *epf, struct epoll_event *events,
			int maxevents, const struct timespec *timeout,
			const sigset_t *sigmask, size_t sigsetsize __unused)
{
	struct epoll_alloc *al = __containerof(epf, struct epoll_alloc, f);
	__nsec deadline;
	int has_hook = !!netkraft_posix_epoll_inline_poll;

	if (unlikely(epf->vol != EPOLL_VOLID))
		return -EINVAL;
	if (unlikely(!events))
		return -EFAULT;
	if (unlikely(maxevents <= 0))
		return -EINVAL;
	if (unlikely(sigmask)) {
		uk_pr_warn_once("STUB: epoll_pwait no sigmask support\n");
		return -ENOSYS;
	}

	if (timeout) {
		__snsec tout = uk_time_spec_to_nsec(timeout);

		if (tout < 0)
			return -EINVAL;
		deadline = ukplat_monotonic_clock() + tout;
	} else {
		deadline = 0;
	}

#if CONFIG_LIBPOSIX_POLL_YIELD
	uk_sched_yield();
#endif /* CONFIG_LIBPOSIX_POLL_YIELD */

	while (1) {
		__nsec slice;
		__nsec now;
		int lvlev = 0;
		int nout = 0;
		struct epoll_entry **pp;

		/* Do not start another drain after a finite deadline.
		 */
		if (deadline && ukplat_monotonic_clock() >= deadline) {
			if (!uk_file_poll_immediate(epf, UKFD_POLLIN))
				break;
		}

		/* Drain before parking when the inline hook is linked.
		 * Adaptive busy-poll: under active traffic, spin-poll the
		 * inline hook for up to NK_EPOLL_BUSY_POLL_NS before falling
		 * back to a 100 us timer park (eliminates 100 us HLT/LAPIC
		 * stalls between back-to-back requests while staying idle
		 * when no traffic is arriving).
		 */
		if (has_hook &&
		    uk_file_poll_immediate(epf, UKFD_POLLIN) == 0) {
			__nsec spin_end = ukplat_monotonic_clock() +
					  NK_EPOLL_BUSY_POLL_NS;
			if (deadline && deadline < spin_end)
				spin_end = deadline;
			do {
				netkraft_posix_epoll_inline_poll();
				if (uk_file_poll_immediate(epf, UKFD_POLLIN))
					break;
				__asm__ __volatile__("pause" ::: "memory");
			} while (ukplat_monotonic_clock() < spin_end);
		}

		/* Bound each park to a slice, never past the caller deadline.
		 */
		slice = deadline;
		if (has_hook) {
			now = ukplat_monotonic_clock();
			slice = now + NK_EPOLL_INLINE_PARK_NS;
			if (deadline && deadline < slice)
				slice = deadline;
		}
		if (!uk_file_poll_until(epf, UKFD_POLLIN, slice)) {
			/* A slice expiry is not a caller timeout for an
			 * infinite wait. Continue until an event arrives.
			 */
			if (!has_hook)
				break;
			if (deadline && ukplat_monotonic_clock() >= deadline)
				break;
			continue;
		}

		uk_file_event_clear(epf, UKFD_POLLIN);
		uk_file_wlock(epf);

		/* Move newly-ready entries from the inbox to the ready list.
		 * The walk below visits only those entries, not every fd. */
		epoll_ready_drain(al);

		/* gather & output event list, walking only ready entries */
		pp = &al->ready;
		while (*pp && nout < maxevents) {
			struct epoll_entry *p = *pp;
			unsigned int revents;
			unsigned int *revp;
			int keep = 0;

#if CONFIG_LIBVFSCORE
			if (p->legacy)
				revp = &p->legacy_cb.revents;
			else
#endif /* CONFIG_LIBVFSCORE */
				revp = &p->revents;

			revents = uk_exchange_n(revp, 0);
			if (revents) {
				if (!IS_EDGEPOLL(p)) {
					unsigned int mask =
						events2mask(p->event.events);
#if CONFIG_LIBVFSCORE
					if (p->legacy) {
						vfs_poll(p->vf, &revents,
							 &p->legacy_cb.ecb);
						revents &= mask;
					} else
#endif /* CONFIG_LIBVFSCORE */
						revents = uk_file_poll_immediate(
							p->f, mask);
					if (revents) {
						lvlev = 1;
						(void)uk_or(revp, revents);
						keep = 1;
					}
				}
				if (revents) {
					events[nout].events = revents;
					events[nout].data = p->event.data;
					nout++;
				}
			}

			if (keep) {
				/* Level entry still ready: keep it queued. */
				pp = &p->ready_next;
			} else {
				/* Consumed or no longer ready. Unlink p from
				 * the ready list first, then release its flag.
				 * A callback may have set events on p while we
				 * worked; re-queue p so those are not lost. */
				*pp = p->ready_next;
				p->ready_next = NULL;
				uk_store_n(&p->on_ready, 0);
				if (uk_load_n(revp))
					epoll_ready_enqueue(al, p);
			}
		}
		uk_file_wunlock(epf);

		/* If lvlev or limited by maxevents, update pollin back in */
		if (lvlev || nout == maxevents)
			uk_file_event_set(epf, UKFD_POLLIN);

		if (nout)
			return nout;
		/* If nout == 0 loop back around */
	}
	/* Timeout */
	return 0;
}

/* Userspace Syscalls */

UK_SYSCALL_R_DEFINE(int, epoll_create, int, size)
{
	if (unlikely(size <= 0))
		return -EINVAL;
	return uk_sys_epoll_create(0);
}

UK_SYSCALL_R_DEFINE(int, epoll_create1, int, flags)
{
	return uk_sys_epoll_create(flags);
}

UK_SYSCALL_R_DEFINE(int, epoll_ctl, int, epfd, int, op, int, fd,
		    struct epoll_event *, event)
{
	int r;
	struct uk_ofile *of = uk_fdtab_get(epfd);

	if (unlikely(!of))
		return -EBADF;
	r = uk_sys_epoll_ctl(of->file, op, fd, event);
	uk_ofile_release(of);
	return r;
}

UK_SYSCALL_R_DEFINE(int, epoll_pwait2, int, epfd, struct epoll_event *, events,
		    int, maxevents, struct timespec *, timeout,
		    const sigset_t *, sigmask, size_t, sigsetsize)
{
	int r;
	struct uk_ofile *of = uk_fdtab_get(epfd);

	if (unlikely(!of))
		return -EBADF;
	r = uk_sys_epoll_pwait2(of->file, events, maxevents,
				timeout, sigmask, sigsetsize);
	uk_ofile_release(of);
	return r;
}

#ifdef epoll_pwait
#undef epoll_pwait
#endif

UK_LLSYSCALL_R_DEFINE(int, epoll_pwait, int, epfd, struct epoll_event *, events,
		      int, maxevents, int, timeout,
		      const sigset_t *, sigmask, size_t, sigsetsize)
{
	int r;
	struct uk_ofile *of = uk_fdtab_get(epfd);

	if (unlikely(!of))
		return -EBADF;
	r = uk_sys_epoll_pwait(of->file, events, maxevents,
			       timeout, sigmask, sigsetsize);
	uk_ofile_release(of);
	return r;
}

UK_SYSCALL_R_DEFINE(int, epoll_wait, int, epfd, struct epoll_event *, events,
		    int, maxevents, int, timeout)
{
	int r;
	struct uk_ofile *of = uk_fdtab_get(epfd);

	if (unlikely(!of))
		return -EBADF;
	r = uk_sys_epoll_pwait(of->file, events, maxevents,
			       timeout, NULL, 0);
	uk_ofile_release(of);
	return r;
}
