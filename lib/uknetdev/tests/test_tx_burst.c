/* SPDX-License-Identifier: BSD-3-Clause */
/* Regression coverage for the uknetdev RX/TX burst contract. */
#include <errno.h>
#include <string.h>

#include <uk/netdev.h>
#include <uk/test.h>

#define TEST_MAX_PKTS 4
#define TEST_TX_HDR_LEN 16

struct burst_test_dev {
	struct uk_netdev netdev; /* Must be first for test_netdev(). */
	struct uk_netdev_data data;

	int rx_status[TEST_MAX_PKTS];
	struct uk_netbuf *rx_packets[TEST_MAX_PKTS];
	unsigned int rx_status_count;
	unsigned int rx_calls;
	unsigned int rx_burst_calls;

	int loopback;
	unsigned int ring_size;
	unsigned int ring_head;
	unsigned int ring_tail;
	struct uk_netbuf *ring[TEST_MAX_PKTS];
	int mutate_tx_len;

	int tx_status[TEST_MAX_PKTS];
	unsigned int tx_status_count;
	unsigned int tx_calls;
	unsigned int tx_burst_calls;
	struct uk_netbuf *tx_accepted[TEST_MAX_PKTS];
	unsigned int tx_accepted_count;
};

#ifdef CONFIG_LIBUKNETDEV_STATS
#if defined(CONFIG_LIBUKNETDEV_TEST)
static struct uk_netdev *stats_lock_watch;
static unsigned int stats_lock_acquires;

void uk_netdev_test_stats_lock(struct uk_netdev *dev)
{
	if (dev == stats_lock_watch)
		stats_lock_acquires++;
	ukarch_spin_lock(&dev->_stats_lock);
}
#endif

static void test_stats_reset(struct uk_netdev *dev)
{
	memset(&dev->_stats, 0, sizeof(dev->_stats));
	ukarch_spin_init(&dev->_stats_lock);
#if defined(CONFIG_LIBUKNETDEV_TEST)
	stats_lock_watch = dev;
	stats_lock_acquires = 0;
#endif
}

static void test_stats_stop_watch(void)
{
#if defined(CONFIG_LIBUKNETDEV_TEST)
	stats_lock_watch = NULL;
#endif
}
#endif

static struct burst_test_dev *test_netdev(struct uk_netdev *dev)
{
	return (struct burst_test_dev *)dev;
}

static int test_rx_one(struct uk_netdev *dev,
		       struct uk_netdev_rx_queue *queue __unused,
		       struct uk_netbuf **pkt)
{
	struct burst_test_dev *mock = test_netdev(dev);
	unsigned int i = mock->rx_calls++;
	int status;

	if (mock->loopback) {
		if (mock->ring_head == mock->ring_tail)
			return 0;
		*pkt = mock->ring[mock->ring_head++ % mock->ring_size];
		status = UK_NETDEV_STATUS_SUCCESS;
		if (mock->ring_head != mock->ring_tail)
			status |= UK_NETDEV_STATUS_MORE;
		return status;
	}

	if (i >= mock->rx_status_count)
		return 0;

	status = mock->rx_status[i];
	if (status >= 0 && (status & UK_NETDEV_STATUS_SUCCESS))
		*pkt = mock->rx_packets[i];

	return status;
}

static int test_tx_one(struct uk_netdev *dev,
		       struct uk_netdev_tx_queue *queue __unused,
		       struct uk_netbuf *pkt)
{
	struct burst_test_dev *mock = test_netdev(dev);
	unsigned int i = mock->tx_calls++;
	int status;

	if (mock->loopback) {
		if (mock->ring_tail - mock->ring_head >= mock->ring_size)
			return 0;
		mock->ring[mock->ring_tail++ % mock->ring_size] = pkt;
		status = UK_NETDEV_STATUS_SUCCESS;
		if (mock->ring_tail - mock->ring_head < mock->ring_size)
			status |= UK_NETDEV_STATUS_MORE;
	} else {
		if (i >= mock->tx_status_count)
			return 0;
		status = mock->tx_status[i];
	}

	if (status >= 0 && (status & UK_NETDEV_STATUS_SUCCESS)) {
		mock->tx_accepted[mock->tx_accepted_count++] = pkt;
		/* Model driver-owned header preparation after acceptance. */
		if (mock->mutate_tx_len)
			pkt->len += TEST_TX_HDR_LEN;
	}

	return status;
}

/* Native mock paths implement the same stop contract as a loopback driver. */
static unsigned int test_rx_burst(struct uk_netdev *dev,
				  struct uk_netdev_rx_queue *queue,
				  struct uk_netbuf *pkts[], unsigned int n)
{
	struct burst_test_dev *mock = test_netdev(dev);
	unsigned int i, rc = 0;

	mock->rx_burst_calls++;
	for (i = 0; i < n; i++) {
		int status = test_rx_one(dev, queue, &pkts[i]);

		if (status < 0 || !(status & UK_NETDEV_STATUS_SUCCESS))
			break;
		rc++;
		if (!(status & UK_NETDEV_STATUS_MORE))
			break;
	}

	return rc;
}

static unsigned int test_tx_burst(struct uk_netdev *dev,
				  struct uk_netdev_tx_queue *queue,
				  struct uk_netbuf *pkts[], unsigned int n)
{
	struct burst_test_dev *mock = test_netdev(dev);
	unsigned int i, rc = 0;

	mock->tx_burst_calls++;
	for (i = 0; i < n; i++) {
		int status = test_tx_one(dev, queue, pkts[i]);

		if (status < 0 || !(status & UK_NETDEV_STATUS_SUCCESS))
			break;
		rc++;
		if (!(status & UK_NETDEV_STATUS_MORE))
			break;
	}

	return rc;
}

static void test_dev_init(struct burst_test_dev *mock, int native)
{
	mock->data.state = UK_NETDEV_RUNNING;
	mock->netdev._data = &mock->data;
	mock->netdev.rx_one = test_rx_one;
	mock->netdev.tx_one = test_tx_one;
	mock->netdev._rx_queue[0] = (struct uk_netdev_rx_queue *)&mock->netdev;
	mock->netdev._tx_queue[0] = (struct uk_netdev_tx_queue *)&mock->netdev;

	if (native) {
		mock->netdev.rx_burst = test_rx_burst;
		mock->netdev.tx_burst = test_tx_burst;
	}

#ifdef CONFIG_LIBUKNETDEV_STATS
	ukarch_spin_init(&mock->netdev._stats_lock);
#endif
}

#ifdef CONFIG_LIBUKNETDEV_STATS
UK_TESTCASE(uknetdev_burst, test_rx_one_chained_stats)
{
	struct burst_test_dev mock = {0};
	struct uk_netbuf rx_head = {.len = 100};
	struct uk_netbuf rx_tail = {.len = 10};
	struct uk_netbuf *pkt = NULL;
	int ret;

	rx_head.next = &rx_tail;
	test_dev_init(&mock, 0);
	mock.rx_status[0] = UK_NETDEV_STATUS_SUCCESS;
	mock.rx_packets[0] = &rx_head;
	mock.rx_status_count = 1;
	test_stats_reset(&mock.netdev);

	ret = uk_netdev_rx_one(&mock.netdev, 0, &pkt);

	test_stats_stop_watch();
	UK_TEST_EXPECT_SNUM_EQ(ret, UK_NETDEV_STATUS_SUCCESS);
	UK_TEST_EXPECT_PTR_EQ(pkt, &rx_head);
	UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.bytes, 110);
	UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.packets, 1);
}
#endif

UK_TESTCASE(uknetdev_burst, test_rx_fallback_matches_native)
{
	unsigned int native;

	for (native = 0; native < 2; native++) {
		struct burst_test_dev mock = {0};
		struct uk_netbuf rx0 = {.len = 100};
		struct uk_netbuf rx0_tail = {.len = 10};
		struct uk_netbuf rx1 = {.len = 200};
		struct uk_netbuf rx2 = {.len = 300};
		struct uk_netbuf sentinel = {0};
		struct uk_netbuf *pkts[] = {&sentinel, &sentinel, &sentinel};
		unsigned int rc;

		rx0.next = &rx0_tail;
		test_dev_init(&mock, native);
		mock.rx_status[0] =
		    UK_NETDEV_STATUS_SUCCESS | UK_NETDEV_STATUS_MORE;
		mock.rx_status[1] =
		    UK_NETDEV_STATUS_SUCCESS; /* queue drained */
		mock.rx_status[2] =
		    UK_NETDEV_STATUS_SUCCESS |
		    UK_NETDEV_STATUS_MORE; /* must not be read */
		mock.rx_packets[0] = &rx0;
		mock.rx_packets[1] = &rx1;
		mock.rx_packets[2] = &rx2;
		mock.rx_status_count = 3;

#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = uk_netdev_rx_burst(&mock.netdev, 0, pkts, 3);

		UK_TEST_EXPECT_SNUM_EQ(rc, 2);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_calls, 2);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_burst_calls, native ? 1 : 0);
		UK_TEST_EXPECT_PTR_EQ(pkts[0], &rx0);
		UK_TEST_EXPECT_PTR_EQ(pkts[1], &rx1);
		UK_TEST_EXPECT_PTR_EQ(pkts[2], &sentinel);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.bytes, 310);
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.packets, 2);
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 1);
#endif
#endif
	}
}

UK_TESTCASE(uknetdev_burst, test_rx_failures_and_empty)
{
	unsigned int native;

	for (native = 0; native < 2; native++) {
		struct burst_test_dev mock = {0};
		struct uk_netbuf rx0 = {.len = 64};
		struct uk_netbuf rx1 = {.len = 128};
		struct uk_netbuf sentinel = {0};
		struct uk_netbuf *pkts[] = {&sentinel, &sentinel, &sentinel};
		unsigned int rc;

		test_dev_init(&mock, native);
		mock.rx_status[0] =
		    UK_NETDEV_STATUS_SUCCESS | UK_NETDEV_STATUS_MORE;
		mock.rx_status[1] = UK_NETDEV_STATUS_MORE; /* no SUCCESS */
		mock.rx_status[2] =
		    UK_NETDEV_STATUS_SUCCESS |
		    UK_NETDEV_STATUS_MORE; /* must not be read */
		mock.rx_packets[0] = &rx0;
		mock.rx_packets[1] = &rx1;
		mock.rx_packets[2] = &rx1;
		mock.rx_status_count = 3;

#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = uk_netdev_rx_burst(&mock.netdev, 0, pkts, 3);

		UK_TEST_EXPECT_SNUM_EQ(rc, 1);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_calls, 2);
		UK_TEST_EXPECT_PTR_EQ(pkts[0], &rx0);
		UK_TEST_EXPECT_PTR_EQ(pkts[1], &sentinel);
		UK_TEST_EXPECT_PTR_EQ(pkts[2], &sentinel);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.bytes, 64);
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.packets, 1);
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 1);
#endif
#endif

		/* A failed receive ends the burst and does not publish its
		 * slot. */
		mock.rx_calls = 0;
		mock.rx_burst_calls = 0;
		mock.rx_status[1] = -EIO;
		pkts[0] = &sentinel;
		pkts[1] = &sentinel;
		pkts[2] = &sentinel;
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = uk_netdev_rx_burst(&mock.netdev, 0, pkts, 3);

		UK_TEST_EXPECT_SNUM_EQ(rc, 1);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_calls, 2);
		UK_TEST_EXPECT_PTR_EQ(pkts[0], &rx0);
		UK_TEST_EXPECT_PTR_EQ(pkts[1], &sentinel);
		UK_TEST_EXPECT_PTR_EQ(pkts[2], &sentinel);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.bytes, 64);
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.packets, 1);
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 1);
#endif
#endif

		/* Zero capacity is empty without calling either driver entry
		 * point. */
		mock.rx_calls = 0;
		mock.rx_burst_calls = 0;
		pkts[0] = &sentinel;
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = uk_netdev_rx_burst(&mock.netdev, 0, pkts, 0);

		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_calls, 0);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_burst_calls, 0);
		UK_TEST_EXPECT_PTR_EQ(pkts[0], &sentinel);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 0);
#endif
#endif

		/* Native/fallback zero means an empty queue, not a received
		 * packet. */
		mock.rx_status_count = 0;
		mock.rx_calls = 0;
		mock.rx_burst_calls = 0;
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = uk_netdev_rx_burst(&mock.netdev, 0, pkts, 3);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_calls, 1);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_burst_calls, native ? 1 : 0);
		UK_TEST_EXPECT_PTR_EQ(pkts[0], &sentinel);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 0);
#endif
#endif
	}
}

UK_TESTCASE(uknetdev_burst, test_tx_fallback_stops_and_keeps_tail)
{
	unsigned int native;

	for (native = 0; native < 2; native++) {
		struct burst_test_dev mock = {0};
		struct uk_netbuf tx0 = {.len = 100};
		struct uk_netbuf tx0_tail = {.len = 10};
		struct uk_netbuf tx1 = {.len = 200};
		struct uk_netbuf tx2 = {.len = 300};
		struct uk_netbuf *pkts[] = {&tx0, &tx1, &tx2};
		unsigned int rc;

		tx0.next = &tx0_tail;
		test_dev_init(&mock, native);
		mock.mutate_tx_len = 1;
		mock.tx_status[0] =
		    UK_NETDEV_STATUS_SUCCESS | UK_NETDEV_STATUS_MORE;
		mock.tx_status[1] = UK_NETDEV_STATUS_MORE; /* no SUCCESS */
		mock.tx_status[2] =
		    UK_NETDEV_STATUS_SUCCESS |
		    UK_NETDEV_STATUS_MORE; /* must not be read */
		mock.tx_status_count = 3;

#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = uk_netdev_tx_burst(&mock.netdev, 0, pkts, 3);

		UK_TEST_EXPECT_SNUM_EQ(rc, 1);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_calls, 2);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_burst_calls, native ? 1 : 0);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_accepted_count, 1);
		UK_TEST_EXPECT_PTR_EQ(mock.tx_accepted[0], &tx0);
		UK_TEST_EXPECT_PTR_EQ(pkts[1], &tx1);
		UK_TEST_EXPECT_PTR_EQ(pkts[2], &tx2);
		UK_TEST_EXPECT_SNUM_EQ(tx0.len, 100 + TEST_TX_HDR_LEN);
		UK_TEST_EXPECT_SNUM_EQ(tx1.len, 200);
		UK_TEST_EXPECT_SNUM_EQ(tx2.len, 300);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.bytes, 110);
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.packets, 1);
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 1);
#endif
#endif
	}
}

UK_TESTCASE(uknetdev_burst, test_tx_failed_submit_stops)
{
	unsigned int native;

	for (native = 0; native < 2; native++) {
		struct burst_test_dev mock = {0};
		struct uk_netbuf tx0 = {.len = 64};
		struct uk_netbuf tx1 = {.len = 128};
		struct uk_netbuf tx2 = {.len = 256};
		struct uk_netbuf *pkts[] = {&tx0, &tx1, &tx2};
		unsigned int rc;

		test_dev_init(&mock, native);
		mock.mutate_tx_len = 1;
		mock.tx_status[0] =
		    UK_NETDEV_STATUS_SUCCESS | UK_NETDEV_STATUS_MORE;
		mock.tx_status[1] = -EIO;
		mock.tx_status[2] =
		    UK_NETDEV_STATUS_SUCCESS | UK_NETDEV_STATUS_MORE;
		mock.tx_status_count = 3;

#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = uk_netdev_tx_burst(&mock.netdev, 0, pkts, 3);

		UK_TEST_EXPECT_SNUM_EQ(rc, 1);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_calls, 2);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_burst_calls, native ? 1 : 0);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_accepted_count, 1);
		UK_TEST_EXPECT_PTR_EQ(mock.tx_accepted[0], &tx0);
		UK_TEST_EXPECT_PTR_EQ(pkts[1], &tx1);
		UK_TEST_EXPECT_PTR_EQ(pkts[2], &tx2);
		UK_TEST_EXPECT_SNUM_EQ(tx0.len, 64 + TEST_TX_HDR_LEN);
		UK_TEST_EXPECT_SNUM_EQ(tx1.len, 128);
		UK_TEST_EXPECT_SNUM_EQ(tx2.len, 256);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.bytes, 64);
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.packets, 1);
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 1);
#endif
#endif
	}
}

UK_TESTCASE(uknetdev_burst, test_tx_native_drains_and_empty)
{
	struct burst_test_dev mock = {0};
	struct uk_netbuf tx0 = {.len = 100};
	struct uk_netbuf tx0_tail = {.len = 10};
	struct uk_netbuf tx1 = {.len = 200};
	struct uk_netbuf tx2 = {.len = 300};
	struct uk_netbuf *pkts[] = {&tx0, &tx1, &tx2};
	unsigned int rc;

	tx0.next = &tx0_tail;
	test_dev_init(&mock, 1);
	mock.mutate_tx_len = 1;
	mock.tx_status[0] = UK_NETDEV_STATUS_SUCCESS | UK_NETDEV_STATUS_MORE;
	mock.tx_status[1] = UK_NETDEV_STATUS_SUCCESS; /* ring drained */
	mock.tx_status[2] = UK_NETDEV_STATUS_SUCCESS |
			    UK_NETDEV_STATUS_MORE; /* must not be read */
	mock.tx_status_count = 3;

#ifdef CONFIG_LIBUKNETDEV_STATS
	test_stats_reset(&mock.netdev);
#endif
	rc = uk_netdev_tx_burst(&mock.netdev, 0, pkts, 3);

	UK_TEST_EXPECT_SNUM_EQ(rc, 2);
	UK_TEST_EXPECT_SNUM_EQ(mock.tx_burst_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(mock.tx_calls, 2);
	UK_TEST_EXPECT_SNUM_EQ(mock.tx_accepted_count, 2);
	UK_TEST_EXPECT_PTR_EQ(mock.tx_accepted[0], &tx0);
	UK_TEST_EXPECT_PTR_EQ(mock.tx_accepted[1], &tx1);
	UK_TEST_EXPECT_PTR_EQ(pkts[2], &tx2);
	UK_TEST_EXPECT_SNUM_EQ(tx0.len, 100 + TEST_TX_HDR_LEN);
	UK_TEST_EXPECT_SNUM_EQ(tx1.len, 200 + TEST_TX_HDR_LEN);
	UK_TEST_EXPECT_SNUM_EQ(tx2.len, 300);
#ifdef CONFIG_LIBUKNETDEV_STATS
	test_stats_stop_watch();
	UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.bytes, 310);
	UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.packets, 2);
#if defined(CONFIG_LIBUKNETDEV_TEST)
	UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 1);
#endif
#endif

	/* Zero accepted packets leaves caller ownership and takes no stats
	 * lock. */
	mock.tx_calls = 0;
	mock.tx_burst_calls = 0;
	mock.tx_accepted_count = 0;
	mock.tx_status[0] = 0;
	mock.tx_status_count = 1;
	tx0.len = 100;
	tx1.len = 200;
	tx2.len = 300;
#ifdef CONFIG_LIBUKNETDEV_STATS
	test_stats_reset(&mock.netdev);
#endif
	rc = uk_netdev_tx_burst(&mock.netdev, 0, pkts, 3);

	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ(mock.tx_burst_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(mock.tx_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(mock.tx_accepted_count, 0);
	UK_TEST_EXPECT_SNUM_EQ(tx0.len, 100);
	UK_TEST_EXPECT_SNUM_EQ(tx1.len, 200);
	UK_TEST_EXPECT_SNUM_EQ(tx2.len, 300);
#ifdef CONFIG_LIBUKNETDEV_STATS
	test_stats_stop_watch();
	UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.bytes, 0);
	UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.packets, 0);
#if defined(CONFIG_LIBUKNETDEV_TEST)
	UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 0);
#endif
#endif
}

static unsigned int test_single_tx_loop(struct uk_netdev *dev,
					struct uk_netbuf *pkts[],
					unsigned int n)
{
	unsigned int i, rc = 0;

	for (i = 0; i < n; i++) {
		int status = uk_netdev_tx_one(dev, 0, pkts[i]);

		if (status < 0 || !(status & UK_NETDEV_STATUS_SUCCESS))
			break;
		rc++;
		if (!(status & UK_NETDEV_STATUS_MORE))
			break;
	}

	return rc;
}

static unsigned int test_single_rx_loop(struct uk_netdev *dev,
					struct uk_netbuf *pkts[],
					unsigned int n)
{
	unsigned int i, rc = 0;

	for (i = 0; i < n; i++) {
		int status = uk_netdev_rx_one(dev, 0, &pkts[i]);

		if (status < 0 || !(status & UK_NETDEV_STATUS_SUCCESS))
			break;
		rc++;
		if (!(status & UK_NETDEV_STATUS_MORE))
			break;
	}

	return rc;
}

UK_TESTCASE(uknetdev_burst, test_loopback_delivery_and_tail)
{
	unsigned int mode;

	/* 0 = wrapper fallback, 1 = native burst, 2 = single-packet reference. */
	for (mode = 0; mode < 3; mode++) {
		struct burst_test_dev mock = {0};
		struct uk_netbuf tx0 = {.len = 100};
		struct uk_netbuf tx1 = {.len = 200};
		struct uk_netbuf tx2 = {.len = 300};
		struct uk_netbuf sentinel = {0};
		struct uk_netbuf *tx_pkts[] = {&tx0, &tx1, &tx2};
		struct uk_netbuf *rx_pkts[] = {&sentinel, &sentinel, &sentinel};
		unsigned int rc;

		test_dev_init(&mock, mode == 1);
		mock.loopback = 1;
		mock.ring_size = 2;

#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = mode == 2 ? test_single_tx_loop(&mock.netdev, tx_pkts, 3) :
			uk_netdev_tx_burst(&mock.netdev, 0, tx_pkts, 3);

		UK_TEST_EXPECT_SNUM_EQ(rc, 2);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_calls, 2);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_burst_calls, mode == 1 ? 1 : 0);
		UK_TEST_EXPECT_SNUM_EQ(mock.tx_accepted_count, 2);
		UK_TEST_EXPECT_PTR_EQ(mock.tx_accepted[0], &tx0);
		UK_TEST_EXPECT_PTR_EQ(mock.tx_accepted[1], &tx1);
		UK_TEST_EXPECT_PTR_EQ(tx_pkts[2], &tx2);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.bytes, 300);
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.tx_m.packets, 2);
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, mode == 2 ? 0 : 1);
#endif
#endif

#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = mode == 2 ? test_single_rx_loop(&mock.netdev, rx_pkts, 3) :
			uk_netdev_rx_burst(&mock.netdev, 0, rx_pkts, 3);

		UK_TEST_EXPECT_SNUM_EQ(rc, 2);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_calls, 2);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_burst_calls, mode == 1 ? 1 : 0);
		UK_TEST_EXPECT_PTR_EQ(rx_pkts[0], &tx0);
		UK_TEST_EXPECT_PTR_EQ(rx_pkts[1], &tx1);
		UK_TEST_EXPECT_PTR_EQ(rx_pkts[2], &sentinel);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.bytes, 300);
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.packets, 2);
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, mode == 2 ? 0 : 1);
#endif
#endif

		/* Empty loopback queue returns zero and leaves the output untouched. */
		mock.rx_calls = 0;
		mock.rx_burst_calls = 0;
		rx_pkts[0] = &sentinel;
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_reset(&mock.netdev);
#endif
		rc = mode == 2 ? test_single_rx_loop(&mock.netdev, rx_pkts, 3) :
			uk_netdev_rx_burst(&mock.netdev, 0, rx_pkts, 3);

		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_calls, 1);
		UK_TEST_EXPECT_SNUM_EQ(mock.rx_burst_calls, mode == 1 ? 1 : 0);
		UK_TEST_EXPECT_PTR_EQ(rx_pkts[0], &sentinel);
#ifdef CONFIG_LIBUKNETDEV_STATS
		test_stats_stop_watch();
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.bytes, 0);
		UK_TEST_EXPECT_SNUM_EQ(mock.netdev._stats.rx_m.packets, 0);
#if defined(CONFIG_LIBUKNETDEV_TEST)
		UK_TEST_EXPECT_SNUM_EQ(stats_lock_acquires, 0);
#endif
#endif
	}
}

uk_testsuite_register(uknetdev_burst, NULL);
