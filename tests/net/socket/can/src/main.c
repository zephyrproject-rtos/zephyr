/*
 * Copyright (c) 2022 Vestas Wind Systems A/S
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/drivers/can.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/socketcan.h>
#include <zephyr/net/socketcan_utils.h>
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

static void socket_can_recv_teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)can_stop(can_dev);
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
	    socket_can_unbound_after, socket_can_recv_teardown);

#define TEST_WAKE_CAN_ID 0x124U
#define WAITER_JOIN_TIMEOUT K_MSEC(2 * TEST_RECV_TIMEOUT_MS)

static K_THREAD_STACK_DEFINE(waiter_stack, 2048 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread waiter_thread;
static bool waiter_started;
static int waiter_res;
static int waiter_errno;
static int wake_filter_id = -1;

static void recv_waiter(void *p1, void *p2, void *p3)
{
	struct socketcan_frame sframe;
	int flags = POINTER_TO_INT(p1);

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	waiter_res = zsock_recv(fd, &sframe, sizeof(sframe), flags);
	waiter_errno = errno;
}

static void start_recv_waiter(int flags)
{
	waiter_started = true;
	(void)k_thread_create(&waiter_thread, waiter_stack, K_THREAD_STACK_SIZEOF(waiter_stack),
			      recv_waiter, INT_TO_POINTER(flags), NULL, NULL,
			      k_thread_priority_get(k_current_get()) - 1, 0, K_NO_WAIT);
	k_yield();
	zassert_equal(k_thread_join(&waiter_thread, K_NO_WAIT), -EBUSY, "recv() did not block");
}

static void join_recv_waiter(void)
{
	zassert_ok(k_thread_join(&waiter_thread, WAITER_JOIN_TIMEOUT), "recv() did not return");
	waiter_started = false;
}

static void socket_can_wake_before(void *fixture)
{
	struct net_sockaddr_can can_addr = {
		.can_family = NET_AF_CAN,
	};
	struct zsock_timeval timeout = {
		.tv_sec = TEST_RECV_TIMEOUT_MS / MSEC_PER_SEC,
	};
	int ret;

	ARG_UNUSED(fixture);

	can_addr.can_ifindex =
		net_if_get_by_iface(net_if_get_first_by_type(&NET_L2_GET_NAME(CANBUS_RAW)));
	zassert_true(can_addr.can_ifindex > 0, "No CAN network interface");

	fd = zsock_socket(NET_AF_CAN, NET_SOCK_RAW, NET_CAN_RAW);
	zassert_true(fd >= 0, "socket() failed (%d)", errno);

	ret = zsock_bind(fd, (struct net_sockaddr *)&can_addr, sizeof(can_addr));
	zassert_ok(ret, "bind() failed (%d)", errno);

	ret = zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
			       sizeof(timeout));
	zassert_ok(ret, "setsockopt() failed (%d)", errno);
}

static void socket_can_wake_after(void *fixture)
{
	socket_can_unbound_after(fixture);

	if (waiter_started && (k_thread_join(&waiter_thread, WAITER_JOIN_TIMEOUT) != 0)) {
		k_thread_abort(&waiter_thread);
	}
	waiter_started = false;

	if (wake_filter_id >= 0) {
		can_remove_rx_filter(can_dev, wake_filter_id);
		wake_filter_id = -1;
	}
}

static void add_wake_filter(void)
{
	struct socketcan_filter sfilter = {
		.can_id = TEST_WAKE_CAN_ID,
		.can_mask = CAN_STD_ID_MASK,
	};
	int ret;

	ret = zsock_setsockopt(fd, NET_SOL_CAN_RAW, NET_CAN_RAW_FILTER, &sfilter,
			       sizeof(sfilter));
	zassert_ok(ret, "setsockopt() failed (%d)", errno);

	wake_filter_id = net_context_get_can_filter_id(zvfs_get_fd_obj(fd, NULL, 0));
}

static void send_wake_frame(void)
{
	struct can_frame frame = {
		.id = TEST_WAKE_CAN_ID,
	};
	int ret;

	ret = can_send(can_dev, &frame, K_MSEC(TEST_RECV_TIMEOUT_MS), NULL, NULL);
	zassert_ok(ret, "can_send() failed (%d)", ret);
}

static void join_recv_waiter_with_frame(void)
{
	join_recv_waiter();
	zassert_equal(waiter_res, sizeof(struct socketcan_frame), "recv() returned %d (%d)",
		      waiter_res, waiter_errno);
}

/**
 * @brief Test that a received frame wakes a recv() blocked with MSG_PEEK
 */
ZTEST(socket_can_wake, test_recv_peek_woken_by_frame)
{
	struct socketcan_frame sframe;
	ssize_t len;

	add_wake_filter();
	start_recv_waiter(ZSOCK_MSG_PEEK);
	send_wake_frame();
	join_recv_waiter_with_frame();

	len = zsock_recv(fd, &sframe, sizeof(sframe), ZSOCK_MSG_DONTWAIT);
	zassert_equal(len, sizeof(sframe), "recv() failed (%d)", errno);
	zassert_equal(sframe.can_id, TEST_WAKE_CAN_ID, "CAN ID not same");
	check_recv_queue_empty();
}

/**
 * @brief Test that a recv() with MSG_PEEK does not keep the frame from another recv()
 */
ZTEST(socket_can_wake, test_recv_woken_after_peek)
{
	struct socketcan_frame sframe;
	int64_t waited;
	ssize_t len;

	add_wake_filter();
	start_recv_waiter(ZSOCK_MSG_PEEK);
	waited = k_uptime_get();
	send_wake_frame();
	len = zsock_recv(fd, &sframe, sizeof(sframe), 0);
	waited = k_uptime_get() - waited;

	join_recv_waiter_with_frame();
	zassert_equal(len, sizeof(sframe), "recv() failed (%d)", errno);
	zassert_true(waited < TEST_RECV_TIMEOUT_MS / 2, "recv() waited %lld ms", waited);
}

static void take_frame_of_waiter(void)
{
	struct zsock_pollfd pfd = {.fd = fd, .events = ZSOCK_POLLIN};
	int prio = k_thread_priority_get(k_current_get());
	struct socketcan_frame sframe;
	int polled;
	int len;

	k_thread_priority_set(k_current_get(), prio - 2);
	send_wake_frame();
	polled = zsock_poll(&pfd, 1, TEST_RECV_TIMEOUT_MS);
	len = zsock_recv(fd, &sframe, sizeof(sframe), ZSOCK_MSG_DONTWAIT);
	k_thread_priority_set(k_current_get(), prio);

	zassert_equal(polled, 1, "No CAN frame received (%d)", polled);
	zassert_equal(len, sizeof(sframe), "recv() did not take the frame");
}

/**
 * @brief Test that a wake-up without a frame does not restart the receive timeout
 */
ZTEST(socket_can_wake, test_recv_timeout_after_taken_frame)
{
	int64_t start = k_uptime_get();
	int64_t waited;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	add_wake_filter();
	start_recv_waiter(0);
	k_msleep(TEST_RECV_TIMEOUT_MS / 2);
	take_frame_of_waiter();
	join_recv_waiter();
	waited = k_uptime_get() - start;

	zassert_equal(waiter_res, -1, "recv() returned %d", waiter_res);
	zassert_equal(waiter_errno, EAGAIN, "Unexpected errno (%d)", waiter_errno);
	zassert_between_inclusive(waited, TEST_RECV_TIMEOUT_MS, TEST_RECV_TIMEOUT_MS * 5 / 4,
				  "recv() waited %lld ms", waited);
}

/**
 * @brief Test that recv() returns a frame queued when the receive timeout ends
 */
ZTEST(socket_can_wake, test_recv_frame_at_timeout)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	add_wake_filter();
	start_recv_waiter(0);
	k_thread_priority_set(&waiter_thread, K_LOWEST_APPLICATION_THREAD_PRIO);
	zassert_not_null(zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock));
	zassert_ok(k_mutex_lock(lock, K_FOREVER));
	send_wake_frame();
	k_msleep(TEST_RECV_TIMEOUT_MS + 100);
	zassert_ok(k_mutex_unlock(lock));
	join_recv_waiter_with_frame();
}

static void check_recv_woken_by_close(int flags)
{
	start_recv_waiter(flags);

	zassert_ok(zsock_close(fd), "close() failed (%d)", errno);
	fd = -1;

	join_recv_waiter();
	zexpect_equal(waiter_res, -1, "recv() returned %d", waiter_res);
	zexpect_equal(waiter_errno, EINTR, "Unexpected errno (%d)", waiter_errno);
}

/**
 * @brief Test that close() wakes a recv() blocked on the socket
 */
ZTEST(socket_can_wake, test_recv_woken_by_close)
{
	check_recv_woken_by_close(0);
}

/**
 * @brief Test that close() wakes a recv() blocked with MSG_PEEK on the socket
 */
ZTEST(socket_can_wake, test_recv_peek_woken_by_close)
{
	check_recv_woken_by_close(ZSOCK_MSG_PEEK);
}

ZTEST(socket_can_recv, test_recv_frame_before_close)
{
	struct can_frame frame = {.id = TEST_RECV_CAN_ID, .dlc = 8U};
	struct zsock_pollfd pfd = {.fd = fd, .events = ZSOCK_POLLIN};
	int prio = k_thread_priority_get(k_current_get());
	int polled, closed;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	check_recv_frame(0);
	k_msleep(10);
	start_recv_waiter(0);
	k_thread_priority_set(k_current_get(), prio - 2);
	zassert_ok(can_send(can_dev, &frame, K_MSEC(TEST_RECV_TIMEOUT_MS), NULL, NULL));
	polled = zsock_poll(&pfd, 1, TEST_RECV_TIMEOUT_MS);
	closed = zsock_close(fd);
	fd = -1;
	k_thread_priority_set(k_current_get(), prio);

	zassert_equal(polled, 1, "no frame queued before close()");
	zassert_ok(closed);
	zassert_ok(k_thread_join(&waiter_thread, WAITER_JOIN_TIMEOUT), "recv() still waits");
	waiter_started = false;
	zassert_equal(waiter_res, sizeof(struct socketcan_frame), "recv() returned %d (%d)",
		      waiter_res, waiter_errno);
}

ZTEST(socket_can_recv, test_frame_received_during_close)
{
	struct can_frame frame = {.id = TEST_RECV_CAN_ID, .dlc = 8U};
	const struct fd_op_vtable *vtable;
	struct net_context *ctx;
	struct k_mem_slab *rx;
	struct k_mutex *lock;
	uint32_t before;
	int closed;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	check_recv_frame(0);
	k_msleep(10);
	net_pkt_get_info(&rx, NULL, NULL, NULL);
	before = k_mem_slab_num_free_get(rx);

	start_recv_waiter(0);
	k_thread_priority_set(&waiter_thread, K_HIGHEST_THREAD_PRIO);
	ctx = zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock);
	zassert_not_null(ctx);
	zassert_ok(k_mutex_lock(lock, K_FOREVER));
	zassert_ok(can_send(can_dev, &frame, K_MSEC(TEST_RECV_TIMEOUT_MS), NULL, NULL));
	k_msleep(10);
	zassert_true(k_mem_slab_num_free_get(rx) < before, "no frame on its way");
	closed = zsock_close(fd);
	fd = -1;
	can_remove_rx_filter(can_dev, net_context_get_can_filter_id(ctx));
	k_yield();
	zassert_ok(k_mutex_unlock(lock));

	zassert_ok(closed);
	zassert_ok(k_thread_join(&waiter_thread, WAITER_JOIN_TIMEOUT), "recv() still waits");
	waiter_started = false;
	k_msleep(10);
	zassert_equal(k_mem_slab_num_free_get(rx), before, "a packet was lost");
}

#if CONFIG_NET_SOCKETS_CAN_RECEIVERS > 1
ZTEST(socket_can_recv, test_frame_without_clone_during_close)
{
	struct can_frame frame = {.id = TEST_RECV_CAN_ID, .dlc = 8U, .data = {[7] = 0x17U}};
	struct net_pkt *held[CONFIG_NET_PKT_RX_COUNT];
	const struct fd_op_vtable *vtable;
	struct socketcan_frame sframe;
	struct k_mem_slab *rx;
	struct k_mutex *lock;
	int first = fd;
	uint32_t before;
	int count = 0;
	int closed;
	int sent;

	check_recv_frame(0);
	socket_can_recv_before(NULL);
	k_msleep(10);
	check_recv_frame(0);
	zassert_equal(zsock_recv(first, &sframe, sizeof(sframe), ZSOCK_MSG_DONTWAIT),
		      sizeof(sframe));

	net_pkt_get_info(&rx, NULL, NULL, NULL);
	before = k_mem_slab_num_free_get(rx);
	zassert_not_null(zvfs_get_fd_obj_and_vtable(first, &vtable, &lock));

	while (k_mem_slab_num_free_get(rx) > 1U) {
		held[count] = net_pkt_rx_alloc(K_NO_WAIT);
		zassert_not_null(held[count]);
		count++;
	}

	zassert_ok(k_mutex_lock(lock, K_FOREVER));
	sent = can_send(can_dev, &frame, K_MSEC(TEST_RECV_TIMEOUT_MS), NULL, NULL);
	k_msleep(200);
	closed = zsock_close(first);
	zassert_ok(k_mutex_unlock(lock));
	k_msleep(200);

	while (count > 0) {
		net_pkt_unref(held[--count]);
	}

	zassert_ok(sent);
	zassert_ok(closed);
	check_recv_frame(0);
	check_recv_queue_empty();
	zassert_equal(k_mem_slab_num_free_get(rx), before, "a packet was lost");
}
#endif

ZTEST_SUITE(socket_can_wake, NULL, socket_can_recv_setup, socket_can_wake_before,
	    socket_can_wake_after, socket_can_recv_teardown);

#endif /* CONFIG_NET_CANBUS */

#endif /* CONFIG_NET_SOCKETS_CAN */
