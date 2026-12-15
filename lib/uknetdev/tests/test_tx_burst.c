/* SPDX-License-Identifier: BSD-3-Clause */
/* Regression for TX statistics when a driver changes accepted packets. */
#include <uk/netdev.h>
#include <uk/test.h>

static unsigned int submitted;

static int test_tx_one(struct uk_netdev *dev __unused,
		       struct uk_netdev_tx_queue *queue __unused,
		       struct uk_netbuf *pkt)
{
	if (submitted == 2)
		return 0;
	++submitted;
	pkt->len += 16; /* Driver-owned header, not part of the frame. */
	return UK_NETDEV_STATUS_SUCCESS | UK_NETDEV_STATUS_MORE;
}

static unsigned int test_tx_burst(struct uk_netdev *dev __unused,
				  struct uk_netdev_tx_queue *queue __unused,
				  struct uk_netbuf *pkts[], unsigned int n)
{
	unsigned int i, accepted = n < 2 ? n : 2;

	for (i = 0; i < accepted; i++)
		pkts[i]->len += 16;
	return accepted;
}

UK_TESTCASE(uknetdev_tx_burst, test_accepted_prefix_statistics)
{
	struct uk_netdev_data data = {.state = UK_NETDEV_RUNNING};
	struct uk_netdev dev = {.tx_one = test_tx_one, ._data = &data};
	struct uk_netbuf first = {.len = 100};
	struct uk_netbuf next = {.len = 10};
	struct uk_netbuf second = {.len = 200};
	struct uk_netbuf tail = {.len = 300};
	struct uk_netbuf *pkts[] = {&first, &second, &tail};
	unsigned int native, rc;

	first.next = &next;
	dev._tx_queue[0] = (struct uk_netdev_tx_queue *)&dev;
	for (native = 0; native < 2; native++) {
		first.len = 100;
		second.len = 200;
		submitted = 0;
		dev.tx_burst = native ? test_tx_burst : NULL;
#ifdef CONFIG_LIBUKNETDEV_STATS
		dev._stats.tx_m.bytes = 0;
		dev._stats.tx_m.packets = 0;
#endif
		rc = uk_netdev_tx_burst(&dev, 0, pkts, 3);
		UK_TEST_EXPECT_SNUM_EQ(rc, 2);
		UK_TEST_EXPECT_SNUM_EQ(tail.len, 300);
#ifdef CONFIG_LIBUKNETDEV_STATS
		UK_TEST_EXPECT_SNUM_EQ(dev._stats.tx_m.bytes, 310);
		UK_TEST_EXPECT_SNUM_EQ(dev._stats.tx_m.packets, 2);
#endif
	}
}

uk_testsuite_register(uknetdev_tx_burst, NULL);
