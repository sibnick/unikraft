#ifndef __MBOX_DEFS_H__
#define __MBOX_DEFS_H__

#include <stddef.h>
#include <uk/semaphore.h>
#include <uk/arch/spinlock.h>
#include <uk/lcpu.h>
#if CONFIG_LIBUKLOCKSTAT
#include <uk/lockstat.h>
#endif

/*
 * NOTE: The definitions below are included by both isr-safe and normal
 * compilation units. Moving one of the inline functions from this file
 * requires special care.
 */

struct uk_mbox {
	size_t len;
	/* Guards the ring indexes. The readsem/writesem tokens bound the
	 * number of concurrent readers/writers, not their identity: with
	 * several CPUs posting to one mailbox (e.g. lwIP's tcpip mbox
	 * fed from per-core RX dispatchers), each writer holds a token
	 * and touches writepos at the same time. Local IRQ masking does
	 * not serialize that pair, so two posts could store into the
	 * same slot and advance writepos by one, losing a message and
	 * desynchronizing the token counts from the ring contents.
	 * [Ticket 8921c68fee]
	 */
	__spinlock lock;
	struct uk_semaphore readsem;
	long readpos;
	struct uk_semaphore writesem;
	long writepos;

	void *msgs[];
};

/*
 * Fetch a message from a mailbox. Internal version that actually does the
 * fetch.
 */
static inline void *_do_mbox_recv(struct uk_mbox *m)
{
	unsigned long irqf;
	void *ret;

	uk_pr_debug("Receive message from mailbox %p\n", m);
	irqf = uk_lcpu_save_irqf();
#if CONFIG_LIBUKLOCKSTAT
	{
		__u64 ls_t0 = uk_lockstat_tsc();

		ukarch_spin_lock(&m->lock);
		uk_lockstat_record_spin(UK_LS_MPI_MBOX, ls_t0);
	}
#else
	ukarch_spin_lock(&m->lock);
#endif
	UK_ASSERT(m->readpos != m->writepos);
	ret = m->msgs[m->readpos];
	m->readpos = (m->readpos + 1) % m->len;
	ukarch_spin_unlock(&m->lock);
	uk_lcpu_restore_irqf(irqf);

	uk_semaphore_up(&m->writesem);

	return ret;
}

/* Posts the "msg" to the mailbox, internal version that actually does the
 * post.
 */
static inline void _do_mbox_post(struct uk_mbox *m, void *msg)
{
	/* The caller got a semaphore token, so we are now allowed to increment
	 * writer, but we still need to prevent concurrency between writers
	 * (interrupt handler vs main, and with SMP also CPU vs CPU): the
	 * token count bounds how many writers there are, not which one
	 * touches writepos, so the index update runs under the mailbox
	 * lock. [Ticket 8921c68fee]
	 */
	unsigned long irqf;

	UK_ASSERT(m);

	irqf = uk_lcpu_save_irqf();
#if CONFIG_LIBUKLOCKSTAT
	{
		__u64 ls_t0 = uk_lockstat_tsc();

		ukarch_spin_lock(&m->lock);
		uk_lockstat_record_spin(UK_LS_MPI_MBOX, ls_t0);
	}
#else
	ukarch_spin_lock(&m->lock);
#endif
	m->msgs[m->writepos] = msg;
	m->writepos = (m->writepos + 1) % m->len;
	UK_ASSERT(m->readpos != m->writepos);
	ukarch_spin_unlock(&m->lock);
	uk_lcpu_restore_irqf(irqf);
	uk_pr_debug("Posted message %p to mailbox %p\n", msg, m);

	uk_semaphore_up(&m->readsem);
}

#endif /* __MBOX_DEFS_H__ */
