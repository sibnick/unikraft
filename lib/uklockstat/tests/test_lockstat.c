/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uklockstat uktest suite [Ticket e3952f3330]: deterministic checks
 * of the TSC-delta clamp that guards the acquire-path cycle totals,
 * and of the counter semantics that consume it. Real cross-CPU TSC
 * skew cannot be injected honestly from a test, so the clamp is
 * checked directly on synthetic negative deltas.
 */

#include <uk/lockstat.h>
#include <uk/test.h>

UK_TESTCASE(uklockstat, test_tsc_delta_clamp)
{
	/* Negative deltas (skewed RDTSC reads across a yield or
	 * migration) must clamp to zero, never underflow.
	 */
	UK_TEST_EXPECT_ZERO(uk_lockstat_delta(1000, 999));
	UK_TEST_EXPECT_ZERO(uk_lockstat_delta((__u64)-1, 5));
	UK_TEST_EXPECT_ZERO(uk_lockstat_delta(1, 0));

	/* Zero and positive deltas are exact. */
	UK_TEST_EXPECT_ZERO(uk_lockstat_delta(1000, 1000));
	UK_TEST_EXPECT(uk_lockstat_delta(1000, 1234) == 234);
	UK_TEST_EXPECT(uk_lockstat_delta(0, (__u64)-1) == (__u64)-1);
}

UK_TESTCASE(uklockstat, test_id_bounds)
{
	struct uk_lockstat_snapshot s;

	/* Out-of-range ids: add drops them, read rejects them. */
	uk_lockstat_add(-1, 1, 1);
	uk_lockstat_add(UK_LS_COUNT, 1, 1);
	UK_TEST_EXPECT_SNUM_EQ(uk_lockstat_read(-1, &s), -1);
	UK_TEST_EXPECT_SNUM_EQ(uk_lockstat_read(UK_LS_COUNT, &s), -1);
	UK_TEST_EXPECT_SNUM_EQ(uk_lockstat_read(UK_LS_ALLOCBBUDDY, NULL), -1);
}

UK_TESTCASE(uklockstat, test_clamped_delta_accumulation)
{
	struct uk_lockstat_snapshot before, after;

	/* The mbox family has no instances in the test kernel, so
	 * these counters are this case's alone and the totals are
	 * exact: one clamped-to-zero delta, one exact delta of 15,
	 * one observed failure.
	 */
	UK_TEST_EXPECT_SNUM_EQ(uk_lockstat_read(UK_LS_MPI_MBOX, &before), 0);
	uk_lockstat_add(UK_LS_MPI_MBOX, uk_lockstat_delta(1000, 900), 0);
	uk_lockstat_add(UK_LS_MPI_MBOX, uk_lockstat_delta(10, 25), 1);
	UK_TEST_EXPECT_SNUM_EQ(uk_lockstat_read(UK_LS_MPI_MBOX, &after), 0);

	UK_TEST_EXPECT_SNUM_EQ((long)(after.acq - before.acq), 2);
	UK_TEST_EXPECT_SNUM_EQ((long)(after.failed - before.failed), 1);
	UK_TEST_EXPECT_SNUM_EQ((long)(after.cycles - before.cycles), 15);
}

/* Counters are sharded by CPU, so a reader must get the sum and a writer
 * must land in exactly one shard. The adds below run on one CPU, so the
 * total delta must appear entirely in the shards - and, since a thread can
 * migrate, may be spread over more than one of them. What must never happen
 * is a total that is not the sum of the shards, which is what a reader that
 * forgot to sum would see. [Ticket 158]
 */
UK_TESTCASE(uklockstat, test_shard_sum)
{
#define LS_T_SHARD_FAM UK_LS_MPI_MBOX
#define LS_T_N 64
	struct uk_lockstat_snapshot b, a, sh, acc;
	unsigned int i;
	__u64 sum;
	int rc;

	/* Shard bounds are enforced, not clamped: an out-of-range shard is a
	 * caller bug and has to be visible as one.
	 */
	UK_TEST_EXPECT_SNUM_EQ(uk_lockstat_read_shard(LS_T_SHARD_FAM, 0, NULL),
			       -1);

	rc = uk_lockstat_read(LS_T_SHARD_FAM, &b);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	for (i = 0; i < LS_T_N; i++)
		uk_lockstat_add(LS_T_SHARD_FAM, 7, 0);
	rc = uk_lockstat_read(LS_T_SHARD_FAM, &a);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ((long)(a.acq - b.acq), LS_T_N);
	UK_TEST_EXPECT_SNUM_EQ((long)(a.cycles - b.cycles), 7LL * LS_T_N);

	acc.acq = acc.failed = acc.cycles = 0;
	sum = 0;
	for (i = 0;; i++) {
		if (uk_lockstat_read_shard(LS_T_SHARD_FAM, i, &sh))
			break;
		acc.acq += sh.acq;
		acc.failed += sh.failed;
		acc.cycles += sh.cycles;
		sum += sh.acq;
	}
	UK_TEST_EXPECT(i > 0);
	UK_TEST_EXPECT_SNUM_EQ(acc.acq, a.acq);
	UK_TEST_EXPECT_SNUM_EQ(acc.cycles, a.cycles);
	UK_TEST_EXPECT_SNUM_EQ((long)sum, (long)a.acq);
}

uk_testsuite_register(uklockstat, NULL);
