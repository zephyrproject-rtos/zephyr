/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests for zero-copy sends with ZSOCK_MSG_ZEROCOPY. The sends go out on an
 * Ethernet interface whose driver holds each packet until the test releases it,
 * as a driver does while its DMA reads the data, and the test checks that the
 * packet points into the buffer of the application and that the error queue
 * reports the send complete only once the packet is gone.
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#include "common.h"

#define SRC_PORT 5000
#define DST_PORT 5001

#define HELD_MAX     (NOTIF_COUNT + 4)
#define WAIT_MS      1000
#define SETTLE_MS    50
#define DATA_LEN     100
#define BIG_DATA_LEN 1600

static const struct net_in_addr my_addr4 = {{{192, 0, 2, 1}}};
static const struct net_in_addr peer_addr4 = {{{192, 0, 2, 2}}};
static const struct net_in_addr netmask4 = {{{255, 255, 255, 0}}};
static const struct net_in6_addr my_addr6 = {
	{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x1}}};
static const struct net_in6_addr peer_addr6 = {
	{{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x2}}};

static uint8_t data[BIG_DATA_LEN];

static struct net_if *zc_iface;

/* Packets the driver holds, in the order it got them */
static struct net_pkt *held[HELD_MAX];
static int held_count;
static struct k_spinlock held_lock;
static K_SEM_DEFINE(held_sem, 0, HELD_MAX);

static void zc_iface_init(struct net_if *iface)
{
	static uint8_t mac[] = {0x00, 0x00, 0x5e, 0x00, 0x53, 0x01};

	ethernet_init(iface);
	(void)net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_ETHERNET);
	zc_iface = iface;
}

static int zc_dev_send(const struct device *dev, struct net_pkt *pkt)
{
	k_spinlock_key_t key;

	ARG_UNUSED(dev);

	key = k_spin_lock(&held_lock);

	if (held_count == ARRAY_SIZE(held)) {
		k_spin_unlock(&held_lock, key);
		return -ENOBUFS;
	}

	held[held_count++] = net_pkt_ref(pkt);
	k_spin_unlock(&held_lock, key);

	k_sem_give(&held_sem);

	return 0;
}

static DEVICE_API(ethernet, zc_dev_api) = {
	.iface_api.init = zc_iface_init,
	.send = zc_dev_send,
};

ETH_NET_DEVICE_INIT(zc_test_dev, "zc_test_dev", NULL, NULL, NULL, NULL,
		    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &zc_dev_api, NET_ETH_MTU);

/* The packet the driver got as the idx'th one, once it has it */
static struct net_pkt *wait_held(int idx)
{
	while (true) {
		k_spinlock_key_t key = k_spin_lock(&held_lock);
		int count = held_count;

		k_spin_unlock(&held_lock, key);

		if (count > idx) {
			return held[idx];
		}

		zassert_equal(k_sem_take(&held_sem, K_MSEC(WAIT_MS)), 0,
			      "driver did not get packet %d", idx);
	}
}

static void release_held(int idx)
{
	struct net_pkt *pkt = held[idx];

	zassert_not_null(pkt, "packet %d released already", idx);
	held[idx] = NULL;
	net_pkt_unref(pkt);
}

static void release_all(void)
{
	for (int i = 0; i < ARRAY_SIZE(held); i++) {
		if (held[i] != NULL) {
			release_held(i);
		}
	}

	held_count = 0;
	k_sem_reset(&held_sem);
}

/* Some buffer of pkt is the len bytes at ptr, not a copy of them */
static bool pkt_has_buf(struct net_pkt *pkt, const void *ptr, size_t len)
{
	for (struct net_buf *buf = pkt->buffer; buf != NULL; buf = buf->frags) {
		if (buf->data == ptr && buf->len == len) {
			return true;
		}
	}

	return false;
}

/* No buffer of pkt points into the data of the application */
static bool pkt_is_copy(struct net_pkt *pkt)
{
	for (struct net_buf *buf = pkt->buffer; buf != NULL; buf = buf->frags) {
		if (buf->data + buf->len > data && buf->data < data + sizeof(data)) {
			return false;
		}
	}

	return true;
}

/* The packet ends with the len bytes at ptr */
static bool pkt_ends_with(struct net_pkt *pkt, const void *ptr, size_t len)
{
	uint8_t tail[DATA_LEN];
	size_t total = net_pkt_get_len(pkt);

	__ASSERT_NO_MSG(len <= sizeof(tail));

	if (total < len) {
		return false;
	}

	net_pkt_cursor_init(pkt);

	if (net_pkt_skip(pkt, total - len) < 0 || net_pkt_read(pkt, tail, len) < 0) {
		return false;
	}

	return memcmp(tail, ptr, len) == 0;
}

static net_socklen_t make_addr(net_sa_family_t family, bool peer, uint16_t port,
			       struct net_sockaddr_storage *ss)
{
	memset(ss, 0, sizeof(*ss));

	if (family == NET_AF_INET) {
		struct net_sockaddr_in *addr4 = (struct net_sockaddr_in *)ss;

		addr4->sin_family = NET_AF_INET;
		addr4->sin_port = net_htons(port);
		addr4->sin_addr = peer ? peer_addr4 : my_addr4;

		return sizeof(*addr4);
	}

	struct net_sockaddr_in6 *addr6 = (struct net_sockaddr_in6 *)ss;

	addr6->sin6_family = NET_AF_INET6;
	addr6->sin6_port = net_htons(port);
	addr6->sin6_addr = peer ? peer_addr6 : my_addr6;

	return sizeof(*addr6);
}

static void bind_to(int sock, net_sa_family_t family, bool peer, uint16_t port)
{
	struct net_sockaddr_storage ss;
	net_socklen_t len = make_addr(family, peer, port, &ss);

	zassert_equal(zsock_bind(sock, (struct net_sockaddr *)&ss, len), 0,
		      "bind() failed, errno %d", errno);
}

/* A UDP socket on the test interface, with the option set */
static int zc_udp_socket(net_sa_family_t family)
{
	int sock = udp_socket(family);

	bind_to(sock, family, false, SRC_PORT);
	zassert_equal(set_zerocopy(sock, 1), 0, "setsockopt() failed, errno %d", errno);

	return sock;
}

static ssize_t send_to_peer(int sock, net_sa_family_t family, const void *buf, size_t len,
			    int flags)
{
	struct net_sockaddr_storage ss;
	net_socklen_t addrlen = make_addr(family, true, DST_PORT, &ss);

	return zsock_sendto(sock, buf, len, flags, (struct net_sockaddr *)&ss, addrlen);
}

static void send_ok(int sock, net_sa_family_t family, const void *buf, size_t len, int flags)
{
	ssize_t ret = send_to_peer(sock, family, buf, len, flags);

	zassert_equal(ret, len, "sendto() returned %d, errno %d", (int)ret, errno);
}

static void wait_errqueue(int sock)
{
	short revents = 0;
	int ret;

	ret = poll_one(sock, 0, WAIT_MS, &revents);
	zassert_equal(ret, 1, "no notification, poll() returned %d", ret);
	zassert_equal(revents, ZSOCK_POLLERR, "revents 0x%x", revents);
}

/* The send is not complete: let the work queue run and check */
static void expect_incomplete(int sock)
{
	k_msleep(SETTLE_MS);
	expect_empty(sock);
}

static void check_udp(net_sa_family_t family)
{
	int sock = zc_udp_socket(family);
	struct net_pkt *pkt;

	send_ok(sock, family, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);

	pkt = wait_held(0);
	zexpect_true(pkt_has_buf(pkt, data, DATA_LEN), "data was copied");
	zexpect_true(pkt_ends_with(pkt, data, DATA_LEN));

	/* The driver still reads the data */
	expect_incomplete(sock);

	release_held(0);
	wait_errqueue(sock);
	expect_notif(sock, 0, 0, false);
	expect_empty(sock);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_udp_ipv4)
{
	check_udp(NET_AF_INET);
}

ZTEST(net_socket_zerocopy_send, test_udp_ipv6)
{
	check_udp(NET_AF_INET6);
}

ZTEST(net_socket_zerocopy_send, test_ids)
{
	int sock = zc_udp_socket(NET_AF_INET);

	for (int i = 0; i < 3; i++) {
		send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
		(void)wait_held(i);
	}

	/* Each send completes when its packet is gone, in any order. Only a
	 * send right after the last one queued merges with it.
	 */
	release_held(1);
	wait_errqueue(sock);
	release_held(0);
	release_held(2);
	k_msleep(SETTLE_MS);

	expect_notif(sock, 1, 1, false);
	expect_notif(sock, 0, 0, false);
	expect_notif(sock, 2, 2, false);
	expect_empty(sock);

	for (int i = 3; i < 6; i++) {
		send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
		(void)wait_held(i);
	}

	for (int i = 3; i < 6; i++) {
		release_held(i);
	}

	wait_errqueue(sock);
	k_msleep(SETTLE_MS);
	expect_notif(sock, 3, 5, false);
	expect_empty(sock);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_sendmsg_iovecs)
{
	int sock = zc_udp_socket(NET_AF_INET6);
	struct net_sockaddr_storage ss;
	struct net_iovec iov[] = {
		{.iov_base = data, .iov_len = 10},
		{.iov_base = data + 10, .iov_len = 0},
		{.iov_base = data + 50, .iov_len = 20},
		{.iov_base = data + 100, .iov_len = 30},
	};
	struct net_msghdr msg = {
		.msg_name = &ss,
		.msg_namelen = make_addr(NET_AF_INET6, true, DST_PORT, &ss),
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	struct net_pkt *pkt;
	ssize_t ret;

	ret = zsock_sendmsg(sock, &msg, ZSOCK_MSG_ZEROCOPY);
	zassert_equal(ret, 60, "sendmsg() returned %d, errno %d", (int)ret, errno);

	/* One buffer for each part that has data */
	pkt = wait_held(0);
	zexpect_true(pkt_has_buf(pkt, data, 10));
	zexpect_true(pkt_has_buf(pkt, data + 50, 20));
	zexpect_true(pkt_has_buf(pkt, data + 100, 30));
	zexpect_equal(net_pkt_get_len(pkt),
		      sizeof(struct net_eth_hdr) + NET_IPV6H_LEN + NET_UDPH_LEN + 60);

	expect_incomplete(sock);
	release_held(0);
	wait_errqueue(sock);
	expect_notif(sock, 0, 0, false);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_flag_without_option)
{
	int sock = udp_socket(NET_AF_INET);

	bind_to(sock, NET_AF_INET, false, SRC_PORT);

	/* As on Linux, the flag does nothing without the option */
	send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	zexpect_true(pkt_is_copy(wait_held(0)));
	zexpect_true(pkt_ends_with(held[0], data, DATA_LEN));
	release_held(0);
	expect_incomplete(sock);

	/* The send took no id */
	zassert_equal(set_zerocopy(sock, 1), 0);
	send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	(void)wait_held(1);
	release_held(1);
	wait_errqueue(sock);
	expect_notif(sock, 0, 0, false);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_option_without_flag)
{
	int sock = zc_udp_socket(NET_AF_INET);

	send_ok(sock, NET_AF_INET, data, DATA_LEN, 0);
	zexpect_true(pkt_is_copy(wait_held(0)));
	release_held(0);
	expect_incomplete(sock);

	/* A send of nothing takes no id either */
	send_ok(sock, NET_AF_INET, data, 0, ZSOCK_MSG_ZEROCOPY);
	(void)wait_held(1);
	release_held(1);
	expect_incomplete(sock);

	send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	(void)wait_held(2);
	release_held(2);
	wait_errqueue(sock);
	expect_notif(sock, 0, 0, false);

	zexpect_equal(zsock_close(sock), 0);
}

/* Send len bytes in parts parts and check whether the data was copied */
static void check_copied(int sock, int idx, int parts, bool copied)
{
	struct net_sockaddr_storage ss;
	struct net_iovec iov[2] = {
		{.iov_base = data, .iov_len = DATA_LEN / 2},
		{.iov_base = data + DATA_LEN / 2, .iov_len = DATA_LEN / 2},
	};
	struct net_msghdr msg = {
		.msg_name = &ss,
		.msg_namelen = make_addr(NET_AF_INET, true, DST_PORT, &ss),
		.msg_iov = iov,
		.msg_iovlen = parts,
	};
	struct net_pkt *pkt;
	ssize_t ret;

	__ASSERT_NO_MSG(parts <= ARRAY_SIZE(iov));

	ret = zsock_sendmsg(sock, &msg, ZSOCK_MSG_ZEROCOPY);
	zassert_equal(ret, parts * (DATA_LEN / 2), "sendmsg() returned %d, errno %d", (int)ret,
		      errno);

	pkt = wait_held(idx);
	zexpect_equal(pkt_is_copy(pkt), copied, "packet %d copied %d", idx, pkt_is_copy(pkt));
	zexpect_true(pkt_ends_with(pkt, data, parts * (DATA_LEN / 2)));

	release_held(idx);
	wait_errqueue(sock);
	expect_notif(sock, idx, idx, copied);
}

ZTEST(net_socket_zerocopy_send, test_copied_by_iface)
{
	int sock = zc_udp_socket(NET_AF_INET);

	/* A driver that cannot send from any memory */
	net_if_set_tx_external_data(zc_iface, false);
	check_copied(sock, 0, 1, true);
	net_if_set_tx_external_data(zc_iface, true);

	/* The header, the link layer header and the data must fit the
	 * buffers the driver takes.
	 */
	net_if_set_tx_sg_frags(zc_iface, 2);
	check_copied(sock, 1, 1, true);
	net_if_set_tx_sg_frags(zc_iface, 3);
	check_copied(sock, 2, 1, false);
	check_copied(sock, 3, 2, true);
	net_if_set_tx_sg_frags(zc_iface, 4);
	check_copied(sock, 4, 2, false);

	zexpect_equal(zsock_close(sock), 0);
}

/* The receiver may get the data after the sender got the notification */
static ssize_t recv_data(int sock, void *buf, size_t len)
{
	short revents = 0;

	zassert_equal(poll_one(sock, ZSOCK_POLLIN, WAIT_MS, &revents), 1, "no data");

	return zsock_recv(sock, buf, len, ZSOCK_MSG_DONTWAIT);
}

ZTEST(net_socket_zerocopy_send, test_copied_loopback)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(DST_PORT),
		.sin_addr = {{{127, 0, 0, 1}}},
	};
	int sock = udp_socket(NET_AF_INET);
	int recv_sock = udp_socket(NET_AF_INET);
	uint8_t buf[DATA_LEN];
	ssize_t ret;

	zassert_equal(zsock_bind(recv_sock, (struct net_sockaddr *)&addr, sizeof(addr)), 0);
	zassert_equal(set_zerocopy(sock, 1), 0);

	/* The receiver can keep the data for as long as it likes */
	ret = zsock_sendto(sock, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY, (struct net_sockaddr *)&addr,
			   sizeof(addr));
	zassert_equal(ret, DATA_LEN, "sendto() returned %d, errno %d", (int)ret, errno);

	wait_errqueue(sock);
	expect_notif(sock, 0, 0, true);

	ret = recv_data(recv_sock, buf, sizeof(buf));
	zexpect_equal(ret, DATA_LEN, "recv() returned %d, errno %d", (int)ret, errno);
	zexpect_mem_equal(buf, data, DATA_LEN);

	zexpect_equal(zsock_close(recv_sock), 0);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_copied_own_address)
{
	int sock = zc_udp_socket(NET_AF_INET);
	int recv_sock = udp_socket(NET_AF_INET);
	struct net_sockaddr_storage ss;
	net_socklen_t addrlen;
	uint8_t buf[DATA_LEN];
	ssize_t ret;

	bind_to(recv_sock, NET_AF_INET, false, DST_PORT);

	/* Sent on an interface that can send from any memory, but to an
	 * address of our own, so the stack hands it to the receiver instead.
	 */
	addrlen = make_addr(NET_AF_INET, false, DST_PORT, &ss);
	ret = zsock_sendto(sock, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY, (struct net_sockaddr *)&ss,
			   addrlen);
	zassert_equal(ret, DATA_LEN, "sendto() returned %d, errno %d", (int)ret, errno);

	/* Complete although the receiver has not read the data yet */
	wait_errqueue(sock);
	expect_notif(sock, 0, 0, true);

	ret = recv_data(recv_sock, buf, sizeof(buf));
	zexpect_equal(ret, DATA_LEN, "recv() returned %d, errno %d", (int)ret, errno);
	zexpect_mem_equal(buf, data, DATA_LEN);

	zexpect_equal(held_count, 0, "sent out on the interface");
	zexpect_equal(zsock_close(recv_sock), 0);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_copied_late)
{
	struct net_pkt *pkt;
	int sock;

	if (CONFIG_NET_TC_TX_COUNT == 0) {
		/* The send hands the packet to the driver itself */
		ztest_test_skip();
	}

	sock = zc_udp_socket(NET_AF_INET);

	/* The interface stops sending from any memory after the send chose
	 * not to copy and before the packet reaches the driver, as when the
	 * stack sends it out on another interface than it was built for.
	 */
	k_sched_lock();
	send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	zexpect_equal(held_count, 0, "packet reached the driver during the send");
	net_if_set_tx_external_data(zc_iface, false);
	k_sched_unlock();

	pkt = wait_held(0);
	zexpect_true(pkt_is_copy(pkt));
	zexpect_true(pkt_ends_with(pkt, data, DATA_LEN));

	/* Complete while the driver still holds the copy */
	wait_errqueue(sock);
	expect_notif(sock, 0, 0, true);

	release_held(0);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_copied_tcp)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(DST_PORT),
		.sin_addr = {{{127, 0, 0, 1}}},
	};
	int server = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	int client = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	uint8_t buf[DATA_LEN];
	int conn;
	ssize_t ret;

	zassert_true(server >= 0 && client >= 0, "socket() failed, errno %d", errno);
	zassert_equal(zsock_bind(server, (struct net_sockaddr *)&addr, sizeof(addr)), 0);
	zassert_equal(zsock_listen(server, 1), 0);
	zassert_equal(zsock_connect(client, (struct net_sockaddr *)&addr, sizeof(addr)), 0,
		      "connect() failed, errno %d", errno);
	conn = zsock_accept(server, NULL, NULL);
	zassert_true(conn >= 0, "accept() failed, errno %d", errno);

	/* TCP copies the data for now */
	zassert_equal(set_zerocopy(client, 1), 0);
	ret = zsock_send(client, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	zassert_equal(ret, DATA_LEN, "send() returned %d, errno %d", (int)ret, errno);

	wait_errqueue(client);
	expect_notif(client, 0, 0, true);

	ret = zsock_recv(conn, buf, sizeof(buf), ZSOCK_MSG_WAITALL);
	zexpect_equal(ret, DATA_LEN, "recv() returned %d, errno %d", (int)ret, errno);
	zexpect_mem_equal(buf, data, DATA_LEN);

	zexpect_equal(zsock_close(conn), 0);
	zexpect_equal(zsock_close(client), 0);
	zexpect_equal(zsock_close(server), 0);
}

ZTEST(net_socket_zerocopy_send, test_budget)
{
	int sock = zc_udp_socket(NET_AF_INET);
	ssize_t ret;

	/* Each send in progress takes a notification */
	for (int i = 0; i < NOTIF_COUNT; i++) {
		send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
		(void)wait_held(i);
	}

	zexpect_equal(count_free_notifs(), 0);

	errno = 0;
	ret = send_to_peer(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	zexpect_equal(ret, -1, "sendto() returned %d", (int)ret);
	zexpect_equal(errno, ENOBUFS, "errno %d", errno);
	k_msleep(SETTLE_MS);
	zexpect_equal(held_count, NOTIF_COUNT, "sent without a notification");

	/* Completed in order, they merge into one and free the rest */
	for (int i = 0; i < NOTIF_COUNT; i++) {
		release_held(i);
	}

	wait_errqueue(sock);
	k_msleep(SETTLE_MS);
	zexpect_equal(count_free_notifs(), NOTIF_COUNT - 1);
	expect_notif(sock, 0, NOTIF_COUNT - 1, false);

	send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	(void)wait_held(NOTIF_COUNT);
	release_held(NOTIF_COUNT);
	wait_errqueue(sock);
	expect_notif(sock, NOTIF_COUNT, NOTIF_COUNT, false);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_failed_send)
{
	int sock = zc_udp_socket(NET_AF_INET);
	struct net_sockaddr_storage ss;
	int one = 1;
	ssize_t ret;

	/* Fails before the data is looked at */
	make_addr(NET_AF_INET, true, DST_PORT, &ss);
	errno = 0;
	ret = zsock_sendto(sock, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY, (struct net_sockaddr *)&ss, 1);
	zexpect_equal(ret, -1);
	zexpect_equal(errno, EINVAL, "errno %d", errno);

	/* Fails after the packet points to the data */
	zassert_equal(zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_DONTFRAG, &one, sizeof(one)),
		      0);
	errno = 0;
	ret = send_to_peer(sock, NET_AF_INET, data, BIG_DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	zexpect_equal(ret, -1);
	zexpect_equal(errno, EMSGSIZE, "errno %d", errno);

	/* Neither took an id nor sent anything */
	expect_incomplete(sock);
	zexpect_equal(count_free_notifs(), NOTIF_COUNT);
	zexpect_equal(held_count, 0);

	send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	(void)wait_held(0);
	release_held(0);
	wait_errqueue(sock);
	expect_notif(sock, 0, 0, false);

	zexpect_equal(zsock_close(sock), 0);
}

static void count_context(struct net_context *ctx, void *user_data)
{
	ARG_UNUSED(ctx);

	(*(int *)user_data)++;
}

static int count_contexts(void)
{
	int count = 0;

	net_context_foreach(count_context, &count);

	return count;
}

ZTEST(net_socket_zerocopy_send, test_close_in_progress)
{
	int before = count_contexts();
	int sock = zc_udp_socket(NET_AF_INET);

	send_ok(sock, NET_AF_INET, data, DATA_LEN, ZSOCK_MSG_ZEROCOPY);
	(void)wait_held(0);

	/* The send keeps the context until it completes */
	zexpect_equal(zsock_close(sock), 0);
	zexpect_equal(count_contexts(), before + 1);

	release_held(0);
	k_msleep(SETTLE_MS);
	zexpect_equal(count_contexts(), before);
	zexpect_equal(count_free_notifs(), NOTIF_COUNT);
}

static ZTEST_BMEM uint8_t user_data_buf[DATA_LEN];
static ZTEST_BMEM struct {
	ssize_t ret;
	int err;
} user_send_result;

static K_THREAD_STACK_DEFINE(user_send_stack, 2048);
static struct k_thread user_send_thread;

static void user_send(void *p1, void *p2, void *p3)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(DST_PORT),
		.sin_addr = peer_addr4,
	};
	int sock = POINTER_TO_INT(p1);

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	user_send_result.ret =
		zsock_sendto(sock, user_data_buf, sizeof(user_data_buf), ZSOCK_MSG_ZEROCOPY,
			     (struct net_sockaddr *)&addr, sizeof(addr));
	user_send_result.err = errno;
}

ZTEST(net_socket_zerocopy_send, test_copied_user_mode)
{
	int sock = zc_udp_socket(NET_AF_INET);
	struct net_pkt *pkt;

	if (!IS_ENABLED(CONFIG_USERSPACE)) {
		zexpect_equal(zsock_close(sock), 0);
		ztest_test_skip();
	}

	memset(user_data_buf, 0x5a, sizeof(user_data_buf));
	k_thread_create(&user_send_thread, user_send_stack, K_THREAD_STACK_SIZEOF(user_send_stack),
			user_send, INT_TO_POINTER(sock), NULL, NULL, K_PRIO_PREEMPT(1),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	zassert_equal(k_thread_join(&user_send_thread, K_SECONDS(5)), 0, "user thread hung");
	zassert_equal(user_send_result.ret, DATA_LEN, "sendto() returned %d, errno %d",
		      (int)user_send_result.ret, user_send_result.err);

	/* The data of a user mode thread is always copied */
	pkt = wait_held(0);
	for (struct net_buf *buf = pkt->buffer; buf != NULL; buf = buf->frags) {
		zexpect_false(buf->data + buf->len > user_data_buf &&
				      buf->data < user_data_buf + sizeof(user_data_buf),
			      "packet points into user memory");
	}

	wait_errqueue(sock);
	expect_notif(sock, 0, 0, true);

	release_held(0);
	zexpect_equal(zsock_close(sock), 0);
}

static int packet_socket(int type)
{
	struct net_sockaddr_ll addr = {
		.sll_family = NET_AF_PACKET,
		.sll_protocol = net_htons(NET_ETH_PTYPE_ALL),
		.sll_ifindex = net_if_get_by_iface(zc_iface),
	};
	int sock = zsock_socket(NET_AF_PACKET, type, net_htons(NET_ETH_PTYPE_ALL));

	zassert_true(sock >= 0, "socket() failed, errno %d", errno);
	zassert_equal(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)), 0,
		      "bind() failed, errno %d", errno);
	zassert_equal(set_zerocopy(sock, 1), 0, "setsockopt() failed, errno %d", errno);

	return sock;
}

static void packet_send(int sock, struct net_iovec *iov, size_t iovlen, size_t len)
{
	struct net_sockaddr_ll addr = {
		.sll_family = NET_AF_PACKET,
		.sll_protocol = net_htons(NET_ETH_PTYPE_IP),
		.sll_ifindex = net_if_get_by_iface(zc_iface),
		.sll_halen = sizeof(struct net_eth_addr),
		.sll_addr = {0x00, 0x00, 0x5e, 0x00, 0x53, 0x02},
	};
	struct net_msghdr msg = {
		.msg_name = &addr,
		.msg_namelen = sizeof(addr),
		.msg_iov = iov,
		.msg_iovlen = iovlen,
	};
	ssize_t ret;

	ret = zsock_sendmsg(sock, &msg, ZSOCK_MSG_ZEROCOPY);
	zassert_equal(ret, len, "sendmsg() returned %d, errno %d", (int)ret, errno);
}

static void check_packet(int type)
{
	int sock = packet_socket(type);
	struct net_iovec iov[] = {
		{.iov_base = data, .iov_len = DATA_LEN},
	};
	struct net_iovec short_iov[] = {
		{.iov_base = data, .iov_len = sizeof(struct net_eth_addr)},
		{.iov_base = data + 50, .iov_len = DATA_LEN - sizeof(struct net_eth_addr)},
	};
	struct net_pkt *pkt;

	packet_send(sock, iov, ARRAY_SIZE(iov), DATA_LEN);
	pkt = wait_held(0);
	zexpect_true(pkt_has_buf(pkt, data, DATA_LEN), "data was copied");

	if (type == NET_SOCK_RAW) {
		/* The frame starts the first buffer */
		zexpect_equal(pkt->buffer->data, data);
		zexpect_equal(net_pkt_get_len(pkt), DATA_LEN);
	} else {
		/* The frame header is not written into the data */
		zexpect_not_equal(pkt->buffer->data, data);
		zexpect_equal(net_pkt_get_len(pkt), sizeof(struct net_eth_hdr) + DATA_LEN);
	}

	expect_incomplete(sock);
	release_held(0);
	wait_errqueue(sock);
	expect_notif(sock, 0, 0, false);

	/* A raw frame whose first part cannot hold the frame header */
	packet_send(sock, short_iov, ARRAY_SIZE(short_iov), DATA_LEN);
	pkt = wait_held(1);
	zexpect_equal(pkt_is_copy(pkt), type == NET_SOCK_RAW);
	release_held(1);
	wait_errqueue(sock);
	expect_notif(sock, 1, 1, type == NET_SOCK_RAW);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy_send, test_packet_raw)
{
	check_packet(NET_SOCK_RAW);
}

ZTEST(net_socket_zerocopy_send, test_packet_dgram)
{
	check_packet(NET_SOCK_DGRAM);
}

static void *setup(void)
{
	zassert_not_null(zc_iface, "no test interface");

	zassert_not_null(net_if_ipv4_addr_add(zc_iface, (struct net_in_addr *)&my_addr4,
					      NET_ADDR_MANUAL, 0));
	zassert_true(net_if_ipv4_set_netmask_by_addr(zc_iface, &my_addr4, &netmask4));
	zassert_not_null(net_if_ipv6_addr_add(zc_iface, (struct net_in6_addr *)&my_addr6,
					      NET_ADDR_MANUAL, 0));
	net_if_flag_set(zc_iface, NET_IF_IPV6_NO_ND);

	for (size_t i = 0; i < sizeof(data); i++) {
		data[i] = (uint8_t)i;
	}

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	release_all();
	net_if_set_tx_external_data(zc_iface, true);
	net_if_set_tx_sg_frags(zc_iface, NET_IF_TX_SG_FRAGS_UNLIMITED);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	release_all();

	/* Every test leaves all notifications free */
	for (int i = 0; i < WAIT_MS / SETTLE_MS && count_free_notifs() != NOTIF_COUNT; i++) {
		k_msleep(SETTLE_MS);
	}

	zassert_equal(count_free_notifs(), NOTIF_COUNT, "notifications leaked");
}

ZTEST_SUITE(net_socket_zerocopy_send, NULL, setup, before, after, NULL);
