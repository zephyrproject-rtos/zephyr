/*
 * Copyright (c) 2022 Vestas Wind Systems A/S
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/drivers/can.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/socketcan.h>
#include <zephyr/net/socketcan_utils.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/ztest.h>

LOG_MODULE_REGISTER(socket_can, LOG_LEVEL_ERR);

/**
 * @brief Test of @a socketcan_to_can_frame()
 */
ZTEST(socket_can, test_socketcan_frame_to_can_frame)
{
	struct socketcan_frame sframe = { 0 };
	struct can_frame expected = { 0 };
	struct can_frame zframe;
	const uint8_t data[SOCKETCAN_MAX_DLEN] = { 0x01, 0x02, 0x03, 0x04,
						   0x05, 0x06, 0x07, 0x08 };

	sframe.can_id = BIT(31) | 1234;
	sframe.len = sizeof(data);
	memcpy(sframe.data, data, sizeof(sframe.data));

	expected.flags = CAN_FRAME_IDE;
	expected.id = 1234U;
	expected.dlc = can_bytes_to_dlc(sizeof(data));
	memcpy(expected.data, data, sizeof(data));

	socketcan_to_can_frame(&sframe, &zframe);

	LOG_HEXDUMP_DBG((const uint8_t *)&sframe, sizeof(sframe), "sframe");
	LOG_HEXDUMP_DBG((const uint8_t *)&zframe, sizeof(zframe), "zframe");
	LOG_HEXDUMP_DBG((const uint8_t *)&expected, sizeof(expected), "expected");

	zassert_equal(zframe.flags, expected.flags, "Flags not equal");
	zassert_equal(zframe.id, expected.id, "CAN id invalid");
	zassert_equal(zframe.dlc, expected.dlc, "Msg length invalid");
	zassert_mem_equal(&zframe.data, &expected.data, can_dlc_to_bytes(expected.dlc),
			  "CAN data not same");

	/* Test RTR flag conversion after comparing data payload */
	sframe.can_id |= BIT(30);
	expected.flags |= CAN_FRAME_RTR;

	socketcan_to_can_frame(&sframe, &zframe);

	zassert_equal(zframe.flags, expected.flags, "Flags not equal");
	zassert_equal(zframe.id, expected.id, "CAN id invalid");
}

/**
 * @brief Test of @a socketcan_from_can_frame()
 */
ZTEST(socket_can, test_can_frame_to_socketcan_frame)
{
	struct socketcan_frame sframe = { 0 };
	struct socketcan_frame expected = { 0 };
	struct can_frame zframe = { 0 };
	const uint8_t data[SOCKETCAN_MAX_DLEN] = { 0x01, 0x02, 0x03, 0x04,
						   0x05, 0x06, 0x07, 0x08 };

	expected.can_id = BIT(31) | 1234;
	expected.len = sizeof(data);
	memcpy(expected.data, data, sizeof(expected.data));

	zframe.flags = CAN_FRAME_IDE;
	zframe.id = 1234U;
	zframe.dlc = can_bytes_to_dlc(sizeof(data));
	memcpy(zframe.data, data, sizeof(data));

	socketcan_from_can_frame(&zframe, &sframe);

	LOG_HEXDUMP_DBG((const uint8_t *)&sframe, sizeof(sframe), "sframe");
	LOG_HEXDUMP_DBG((const uint8_t *)&zframe, sizeof(zframe), "zframe");
	LOG_HEXDUMP_DBG((const uint8_t *)&expected, sizeof(expected), "expected");

	zassert_equal(sframe.can_id, expected.can_id, "CAN ID not same");
	zassert_equal(sframe.len, expected.len, "CAN msg length not same");
	zassert_mem_equal(&sframe.data, &expected.data, sizeof(sframe.data), "CAN data not same");

	/* Test RTR flag conversion after comparing data payload */
	expected.can_id |= BIT(30);
	zframe.flags |= CAN_FRAME_RTR;

	socketcan_from_can_frame(&zframe, &sframe);
	zassert_equal(sframe.can_id, expected.can_id, "CAN ID not same");
}

/**
 * @brief Test of @a socketcan_to_can_filter()
 */
ZTEST(socket_can, test_socketcan_filter_to_can_filter)
{
	struct socketcan_filter sfilter = { 0 };
	struct can_filter expected = { 0 };
	struct can_filter zfilter = { 0 };

	sfilter.can_id = BIT(31) | 1234;
	sfilter.can_mask = BIT(31) | 1234;

	expected.flags = CAN_FILTER_IDE;
	expected.id = 1234U;
	expected.mask = 1234U;

	socketcan_to_can_filter(&sfilter, &zfilter);

	LOG_HEXDUMP_DBG((const uint8_t *)&zfilter, sizeof(zfilter), "zfilter");
	LOG_HEXDUMP_DBG((const uint8_t *)&sfilter, sizeof(sfilter), "sfilter");
	LOG_HEXDUMP_DBG((const uint8_t *)&expected, sizeof(expected), "expected");

	zassert_equal(zfilter.flags, expected.flags, "Flags not equal");
	zassert_equal(zfilter.id, expected.id, "CAN id invalid");
	zassert_equal(zfilter.mask, expected.mask, "id mask not set");
}

/**
 * @brief Test of @a socketcan_from_can_filter()
 */
ZTEST(socket_can, test_can_filter_to_socketcan_filter)
{
	struct socketcan_filter sfilter = { 0 };
	struct socketcan_filter expected = { 0 };
	struct can_filter zfilter = { 0 };

	expected.can_id = BIT(31) | 1234;
	expected.can_mask = BIT(31) | 1234;
#ifndef CONFIG_CAN_ACCEPT_RTR
	expected.can_mask |= BIT(30);
#endif /* !CONFIG_CAN_ACCEPT_RTR */

	zfilter.flags = CAN_FILTER_IDE;
	zfilter.id = 1234U;
	zfilter.mask = 1234U;

	socketcan_from_can_filter(&zfilter, &sfilter);

	LOG_HEXDUMP_DBG((const uint8_t *)&zfilter, sizeof(zfilter), "zfilter");
	LOG_HEXDUMP_DBG((const uint8_t *)&sfilter, sizeof(sfilter), "sfilter");
	LOG_HEXDUMP_DBG((const uint8_t *)&expected, sizeof(expected), "expected");

	zassert_equal(sfilter.can_id, expected.can_id, "CAN ID not same");
	zassert_equal(sfilter.can_mask, expected.can_mask, "CAN mask not same");
}

ZTEST_SUITE(socket_can, NULL, NULL, NULL, NULL, NULL);

#if defined(CONFIG_NET_SOCKETS_CAN)

static int fd = -1;

static void socket_can_unbound_before(void *fixture)
{
	ARG_UNUSED(fixture);

	fd = zsock_socket(NET_AF_CAN, NET_SOCK_RAW, NET_CAN_RAW);
	zassert_true(fd >= 0, "socket() failed (%d)", errno);
}

static void socket_can_unbound_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (fd >= 0) {
		(void)zsock_close(fd);
		fd = -1;
	}
}

/**
 * @brief Test that CAN_RAW_FILTER cannot be set before the socket is bound
 */
ZTEST(socket_can_unbound, test_setsockopt_filter)
{
	struct socketcan_filter sfilter = {
		.can_id = 0x1,
		.can_mask = 0x7ffU,
	};
	int ret;

	ret = zsock_setsockopt(fd, NET_SOL_CAN_RAW, NET_CAN_RAW_FILTER, &sfilter, sizeof(sfilter));
	zexpect_equal(ret, -1, "setsockopt() succeeded on unbound socket");
	zexpect_equal(errno, ENODEV, "Unexpected errno (%d)", errno);
}

/**
 * @brief Test that CAN_RAW_FILTER cannot be read before the socket is bound
 */
ZTEST(socket_can_unbound, test_getsockopt_filter)
{
	struct socketcan_filter sfilter;
	net_socklen_t optlen = sizeof(sfilter);
	int ret;

	ret = zsock_getsockopt(fd, NET_SOL_CAN_RAW, NET_CAN_RAW_FILTER, &sfilter, &optlen);
	zexpect_equal(ret, -1, "getsockopt() succeeded on unbound socket");
	zexpect_equal(errno, ENODEV, "Unexpected errno (%d)", errno);
}

ZTEST_SUITE(socket_can_unbound, NULL, NULL, socket_can_unbound_before, socket_can_unbound_after,
	    NULL);

#if defined(CONFIG_NET_CANBUS)

#define TEST_RECV_CAN_ID 0x123U
#define TEST_RECV_TIMEOUT_MS 1000

static const struct device *const can_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_canbus));

static void *socket_can_recv_setup(void)
{
	int ret;

	zassert_true(device_is_ready(can_dev), "CAN device not ready");

	ret = can_set_mode(can_dev, CAN_MODE_LOOPBACK);
	zassert_ok(ret, "can_set_mode() failed (%d)", ret);

	ret = can_start(can_dev);
	zassert_ok(ret, "can_start() failed (%d)", ret);

	return NULL;
}

static void socket_can_recv_before(void *fixture)
{
	struct net_sockaddr_can can_addr = {
		.can_family = NET_AF_CAN,
	};
	struct socketcan_filter sfilter = {
		.can_id = TEST_RECV_CAN_ID,
		.can_mask = CAN_STD_ID_MASK,
	};
	struct can_frame frame = {
		.id = TEST_RECV_CAN_ID,
		.dlc = 8U,
		.data = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17},
	};
	struct zsock_pollfd pfd;
	int ret;

	ARG_UNUSED(fixture);

	can_addr.can_ifindex =
		net_if_get_by_iface(net_if_get_first_by_type(&NET_L2_GET_NAME(CANBUS_RAW)));
	zassert_true(can_addr.can_ifindex > 0, "No CAN network interface");

	fd = zsock_socket(NET_AF_CAN, NET_SOCK_RAW, NET_CAN_RAW);
	zassert_true(fd >= 0, "socket() failed (%d)", errno);

	ret = zsock_bind(fd, (struct net_sockaddr *)&can_addr, sizeof(can_addr));
	zassert_ok(ret, "bind() failed (%d)", errno);

	ret = zsock_setsockopt(fd, NET_SOL_CAN_RAW, NET_CAN_RAW_FILTER, &sfilter,
			       sizeof(sfilter));
	zassert_ok(ret, "setsockopt() failed (%d)", errno);

	ret = can_send(can_dev, &frame, K_MSEC(TEST_RECV_TIMEOUT_MS), NULL, NULL);
	zassert_ok(ret, "can_send() failed (%d)", ret);

	pfd.fd = fd;
	pfd.events = ZSOCK_POLLIN;
	ret = zsock_poll(&pfd, 1, TEST_RECV_TIMEOUT_MS);
	zassert_equal(ret, 1, "No CAN frame received (%d)", ret);
}

static void check_recv_frame(int flags)
{
	struct socketcan_frame sframe;
	ssize_t len;

	memset(&sframe, 0, sizeof(sframe));

	len = zsock_recv(fd, &sframe, sizeof(sframe), flags | ZSOCK_MSG_DONTWAIT);
	zassert_equal(len, sizeof(sframe), "recv() failed (%d)", errno);
	zassert_equal(sframe.can_id, TEST_RECV_CAN_ID, "CAN ID not same");
	zassert_equal(sframe.len, 8U, "Length not same");
	zassert_equal(sframe.data[7], 0x17U, "Data not same");
}

static void check_recv_queue_empty(void)
{
	struct socketcan_frame sframe;
	ssize_t len;

	len = zsock_recv(fd, &sframe, sizeof(sframe), ZSOCK_MSG_DONTWAIT);
	zassert_equal(len, -1, "Unexpected CAN frame received");
	zassert_equal(errno, EAGAIN, "Unexpected errno (%d)", errno);
}

/**
 * @brief Test that recv() rejects a buffer that cannot hold a CAN frame
 */
ZTEST(socket_can_recv, test_recv_short_buffer)
{
	uint8_t buf[sizeof(struct socketcan_frame)];
	ssize_t len;

	memset(buf, 0xa5, sizeof(buf));

	len = zsock_recv(fd, buf, 1U, ZSOCK_MSG_DONTWAIT);
	zassert_equal(len, -1, "recv() succeeded with a short buffer");
	zassert_equal(errno, EINVAL, "Unexpected errno (%d)", errno);

	for (size_t i = 0U; i < sizeof(buf); i++) {
		zassert_equal(buf[i], 0xa5U, "Byte %zu written", i);
	}

	len = zsock_recv(fd, buf, sizeof(buf) - 1U, ZSOCK_MSG_DONTWAIT);
	zassert_equal(len, -1, "recv() succeeded with a short buffer");
	zassert_equal(errno, EINVAL, "Unexpected errno (%d)", errno);

	/* The rejected calls must not consume the queued frame */
	check_recv_frame(0);
	check_recv_queue_empty();
}

/**
 * @brief Test that MSG_PEEK leaves the frame queued for the next recv()
 */
ZTEST(socket_can_recv, test_recv_peek)
{
	check_recv_frame(ZSOCK_MSG_PEEK);
	check_recv_frame(ZSOCK_MSG_PEEK);
	check_recv_frame(0);
	check_recv_queue_empty();
}

ZTEST_SUITE(socket_can_recv, NULL, socket_can_recv_setup, socket_can_recv_before,
	    socket_can_unbound_after, NULL);

#define TEST_RX_SETTLE K_MSEC(50)

static void *socket_can_release_setup(void)
{
	int ret;

	zassert_true(device_is_ready(can_dev), "CAN device not ready");

	ret = can_stop(can_dev);
	zassert_true(ret == 0 || ret == -EALREADY, "can_stop() failed (%d)", ret);

	ret = can_set_mode(can_dev, CAN_MODE_LOOPBACK);
	zassert_ok(ret, "can_set_mode() failed (%d)", ret);

	ret = can_start(can_dev);
	zassert_ok(ret, "can_start() failed (%d)", ret);

	return NULL;
}

static void socket_can_release_teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)can_stop(can_dev);
}

static uint32_t rx_pkts_free(void)
{
	struct k_mem_slab *rx, *tx;
	struct net_buf_pool *rx_data, *tx_data;

	net_pkt_get_info(&rx, &tx, &rx_data, &tx_data);

	return k_mem_slab_num_free_get(rx);
}

static int open_socket_with_filters(const uint32_t *can_ids, size_t count)
{
	struct net_sockaddr_can can_addr = {
		.can_family = NET_AF_CAN,
	};
	int sock;
	int ret;

	can_addr.can_ifindex =
		net_if_get_by_iface(net_if_get_first_by_type(&NET_L2_GET_NAME(CANBUS_RAW)));
	zassert_true(can_addr.can_ifindex > 0, "No CAN network interface");

	sock = zsock_socket(NET_AF_CAN, NET_SOCK_RAW, NET_CAN_RAW);
	zassert_true(sock >= 0, "socket() failed (%d)", errno);

	ret = zsock_bind(sock, (struct net_sockaddr *)&can_addr, sizeof(can_addr));
	zassert_ok(ret, "bind() failed (%d)", errno);

	for (size_t i = 0; i < count; i++) {
		struct socketcan_filter sfilter = {
			.can_id = can_ids[i],
			.can_mask = CAN_STD_ID_MASK,
		};

		ret = zsock_setsockopt(sock, NET_SOL_CAN_RAW, NET_CAN_RAW_FILTER, &sfilter,
				       sizeof(sfilter));
		zassert_ok(ret, "setsockopt() failed (%d)", errno);
	}

	return sock;
}

static int open_filtered_socket(void)
{
	const uint32_t can_id = TEST_RECV_CAN_ID;

	return open_socket_with_filters(&can_id, 1);
}

static void send_frame(uint32_t can_id)
{
	struct can_frame frame = {
		.id = can_id,
		.dlc = 8U,
	};
	int ret;

	ret = can_send(can_dev, &frame, K_MSEC(TEST_RECV_TIMEOUT_MS), NULL, NULL);
	zassert_ok(ret, "can_send() failed (%d)", ret);
}

static void send_test_frame(void)
{
	send_frame(TEST_RECV_CAN_ID);
}

/* Number of frames queued on the socket once delivery has settled */
static int frames_queued(int sock)
{
	struct socketcan_frame sframe;
	int count = 0;

	k_sleep(TEST_RX_SETTLE);

	while (zsock_recv(sock, &sframe, sizeof(sframe), ZSOCK_MSG_DONTWAIT) ==
	       sizeof(sframe)) {
		count++;
	}

	zexpect_equal(errno, EAGAIN, "Unexpected errno (%d)", errno);

	return count;
}

/**
 * @brief Test that close() releases the network context of the socket
 */
ZTEST(socket_can_release, test_close_releases_context)
{
	for (int i = 0; i < 2 * CONFIG_NET_MAX_CONTEXTS; i++) {
		int sock = open_filtered_socket();

		zassert_ok(zsock_close(sock), "close() failed (%d)", errno);
	}
}

/**
 * @brief Test that close() frees a frame that was not read
 */
ZTEST(socket_can_release, test_close_frees_queued_frame)
{
	uint32_t free_before = rx_pkts_free();
	struct zsock_pollfd pfd;
	int ret;

	pfd.fd = open_filtered_socket();
	pfd.events = ZSOCK_POLLIN;

	send_test_frame();

	ret = zsock_poll(&pfd, 1, TEST_RECV_TIMEOUT_MS);
	zassert_equal(ret, 1, "No CAN frame received (%d)", ret);
	zexpect_equal(rx_pkts_free(), free_before - 1U, "Frame not queued");

	zassert_ok(zsock_close(pfd.fd), "close() failed (%d)", errno);
	zexpect_equal(rx_pkts_free(), free_before, "Queued frame not freed");
}

/**
 * @brief Test that a frame delivered while the socket closes is freed
 *
 * The socket lock is held while the frame arrives, so the receive callback
 * waits for it and runs only after close() has released the socket.
 */
ZTEST(socket_can_release, test_close_frees_frame_in_flight)
{
	uint32_t free_before = rx_pkts_free();
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	int sock;

	sock = open_filtered_socket();
	zassert_not_null(zvfs_get_fd_obj_and_vtable(sock, &vtable, &lock), "No fd object");

	zassert_ok(k_mutex_lock(lock, K_FOREVER));

	send_test_frame();
	k_sleep(TEST_RX_SETTLE);

	zexpect_ok(zsock_close(sock), "close() failed (%d)", errno);
	zassert_ok(k_mutex_unlock(lock));

	k_sleep(TEST_RX_SETTLE);
	zexpect_equal(rx_pkts_free(), free_before, "Frame leaked");
}

/**
 * @brief Test that close() removes the driver filter of the socket
 *
 * A filter left in the driver delivers every later frame once more.
 */
ZTEST(socket_can_release, test_close_removes_filter)
{
	struct socketcan_frame sframe;
	struct zsock_pollfd pfd;
	ssize_t len;
	int sock;
	int ret;

	sock = open_filtered_socket();
	zassert_ok(zsock_close(sock), "close() failed (%d)", errno);

	pfd.fd = open_filtered_socket();
	pfd.events = ZSOCK_POLLIN;

	send_test_frame();

	ret = zsock_poll(&pfd, 1, TEST_RECV_TIMEOUT_MS);
	zassert_equal(ret, 1, "No CAN frame received (%d)", ret);
	k_sleep(TEST_RX_SETTLE);

	len = zsock_recv(pfd.fd, &sframe, sizeof(sframe), ZSOCK_MSG_DONTWAIT);
	zexpect_equal(len, sizeof(sframe), "recv() failed (%d)", errno);

	len = zsock_recv(pfd.fd, &sframe, sizeof(sframe), ZSOCK_MSG_DONTWAIT);
	zexpect_equal(len, -1, "Frame received twice");
	zexpect_equal(errno, EAGAIN, "Unexpected errno (%d)", errno);

	zassert_ok(zsock_close(pfd.fd), "close() failed (%d)", errno);
}

/**
 * @brief Test that close() keeps a driver filter another socket shares
 *
 * Only the first socket with a filter installs it in the driver. Closing it
 * must leave the filter for the other socket, and closing the other socket
 * must remove that filter and no other.
 */
ZTEST(socket_can_release, test_close_shared_filter)
{
	const uint32_t other_id = 0x200U;
	const uint32_t shared_id = TEST_RECV_CAN_ID;
	int other, first, second, again;

	if (CONFIG_NET_SOCKETS_CAN_RECEIVERS < 3) {
		ztest_test_skip();
	}

	other = open_socket_with_filters(&other_id, 1);
	first = open_socket_with_filters(&shared_id, 1);
	second = open_socket_with_filters(&shared_id, 1);

	zassert_ok(zsock_close(first), "close() failed (%d)", errno);

	send_frame(shared_id);
	zexpect_equal(frames_queued(second), 1, "Shared filter not kept");

	zassert_ok(zsock_close(second), "close() failed (%d)", errno);

	send_frame(other_id);
	zexpect_equal(frames_queued(other), 1, "Filter of another socket removed");

	again = open_socket_with_filters(&shared_id, 1);

	send_frame(shared_id);
	zexpect_equal(frames_queued(again), 1, "Shared filter not removed");

	zassert_ok(zsock_close(again), "close() failed (%d)", errno);
	zassert_ok(zsock_close(other), "close() failed (%d)", errno);
}

/**
 * @brief Test that close() handles each filter of a socket with several
 */
ZTEST(socket_can_release, test_close_several_filters)
{
	const uint32_t can_ids[] = { 0x300U, 0x301U };
	int owner, sharer, again;

	if (CONFIG_NET_SOCKETS_CAN_RECEIVERS < 3) {
		ztest_test_skip();
	}

	owner = open_socket_with_filters(can_ids, ARRAY_SIZE(can_ids));
	sharer = open_socket_with_filters(&can_ids[1], 1);

	zassert_ok(zsock_close(owner), "close() failed (%d)", errno);

	send_frame(can_ids[1]);
	zexpect_equal(frames_queued(sharer), 1, "Shared filter not kept");

	again = open_socket_with_filters(&can_ids[0], 1);

	send_frame(can_ids[0]);
	zexpect_equal(frames_queued(again), 1, "Filter not removed");

	zassert_ok(zsock_close(again), "close() failed (%d)", errno);
	zassert_ok(zsock_close(sharer), "close() failed (%d)", errno);

	again = open_socket_with_filters(&can_ids[1], 1);

	send_frame(can_ids[1]);
	zexpect_equal(frames_queued(again), 1, "Shared filter not removed");

	zassert_ok(zsock_close(again), "close() failed (%d)", errno);
}

ZTEST_SUITE(socket_can_release, NULL, socket_can_release_setup, NULL, NULL,
	    socket_can_release_teardown);

#endif /* CONFIG_NET_CANBUS */

#endif /* CONFIG_NET_SOCKETS_CAN */
