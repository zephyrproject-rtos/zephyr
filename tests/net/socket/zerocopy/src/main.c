/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests for SO_ZEROCOPY and the socket error queue. No send path produces
 * notifications yet, so the tests queue them with zsock_errqueue_put(), as
 * the completion of a zero-copy send will.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_SOCKETS_LOG_LEVEL);

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/ztest.h>

#include "sockets_internal.h"

#define NOTIF_COUNT CONFIG_NET_SOCKETS_ZEROCOPY_NOTIF_COUNT

#define SERVER_PORT 4242

#define WAKE_DELAY_MS   100
#define POLL_TIMEOUT_MS 2000

/* Length of the ancillary data of a notification, by socket family */
#define EE_LEN_V4     (sizeof(struct net_sock_extended_err) + sizeof(struct net_sockaddr_in))
#define EE_LEN_V6     (sizeof(struct net_sock_extended_err) + sizeof(struct net_sockaddr_in6))
#define EE_LEN_PACKET sizeof(struct net_sock_extended_err)

struct notif_read {
	struct net_sock_extended_err ee;
	uint8_t offender[sizeof(struct net_sockaddr_in6)];
	int level;
	int type;
	size_t cmsg_len;
	size_t controllen;
	int flags;
	net_socklen_t namelen;
};

static struct net_context *sock_ctx(int sock)
{
	struct net_context *ctx = zvfs_get_fd_obj(sock, NULL, 0);

	zassert_not_null(ctx, "no context for socket %d", sock);

	return ctx;
}

static bool queue_notif(int sock, uint32_t lo, uint32_t hi, bool copied)
{
	struct zsock_zc_notif *notif = zsock_zc_notif_alloc();

	if (notif == NULL) {
		return false;
	}

	notif->lo = lo;
	notif->hi = hi;
	notif->copied = copied;

	zsock_errqueue_put(sock_ctx(sock), notif);

	return true;
}

static int count_free_notifs(void)
{
	struct zsock_zc_notif *notifs[NOTIF_COUNT + 1];
	int count = 0;

	while (count < ARRAY_SIZE(notifs)) {
		notifs[count] = zsock_zc_notif_alloc();
		if (notifs[count] == NULL) {
			break;
		}

		count++;
	}

	for (int i = 0; i < count; i++) {
		zsock_zc_notif_free(notifs[i]);
	}

	return count;
}

/* Read one notification. Returns what recvmsg() returned, the rest is in r */
static ssize_t read_notif(int sock, size_t controllen, struct notif_read *r)
{
	uint8_t control[NET_CMSG_SPACE(EE_LEN_V6) + 8] __aligned(8) = {0};
	struct net_sockaddr_in6 name;
	struct net_msghdr msg = {0};
	struct net_cmsghdr *cmsg;
	ssize_t ret;

	__ASSERT_NO_MSG(controllen <= sizeof(control));

	memset(r, 0, sizeof(*r));
	memset(&name, 0xaa, sizeof(name));

	msg.msg_name = &name;
	msg.msg_namelen = sizeof(name);
	msg.msg_control = (controllen > 0U) ? control : NULL;
	msg.msg_controllen = controllen;
	msg.msg_flags = 0x5a5a;

	ret = zsock_recvmsg(sock, &msg, ZSOCK_MSG_ERRQUEUE);
	if (ret < 0) {
		return ret;
	}

	r->flags = msg.msg_flags;
	r->controllen = msg.msg_controllen;
	r->namelen = msg.msg_namelen;

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	if (cmsg == NULL) {
		return ret;
	}

	r->level = cmsg->cmsg_level;
	r->type = cmsg->cmsg_type;
	r->cmsg_len = cmsg->cmsg_len;
	memcpy(&r->ee, NET_CMSG_DATA(cmsg), sizeof(r->ee));

	if (cmsg->cmsg_len > NET_CMSG_LEN(sizeof(r->ee))) {
		memcpy(r->offender, NET_CMSG_DATA(cmsg) + sizeof(r->ee),
		       MIN(sizeof(r->offender), cmsg->cmsg_len - NET_CMSG_LEN(sizeof(r->ee))));
	}

	return ret;
}

static void expect_empty(int sock)
{
	struct notif_read r;
	ssize_t ret;

	errno = 0;
	ret = read_notif(sock, NET_CMSG_SPACE(EE_LEN_V6), &r);
	zexpect_equal(ret, -1, "error queue not empty");
	zexpect_equal(errno, EAGAIN, "errno %d", errno);
}

static void expect_notif(int sock, uint32_t lo, uint32_t hi, bool copied)
{
	struct notif_read r;
	ssize_t ret;

	ret = read_notif(sock, NET_CMSG_SPACE(EE_LEN_V6), &r);
	zassert_equal(ret, 0, "recvmsg() returned %d, errno %d", (int)ret, errno);
	zexpect_equal(r.flags, ZSOCK_MSG_ERRQUEUE, "flags 0x%x", r.flags);
	zexpect_equal(r.ee.ee_errno, 0);
	zexpect_equal(r.ee.ee_origin, ZSOCK_SO_EE_ORIGIN_ZEROCOPY);
	zexpect_equal(r.ee.ee_type, 0);
	zexpect_equal(r.ee.ee_code, copied ? ZSOCK_SO_EE_CODE_ZEROCOPY_COPIED : 0);
	zexpect_equal(r.ee.ee_info, lo, "lo %u, expected %u", r.ee.ee_info, lo);
	zexpect_equal(r.ee.ee_data, hi, "hi %u, expected %u", r.ee.ee_data, hi);
}

static int udp_socket(net_sa_family_t family)
{
	int sock = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);

	zassert_true(sock >= 0, "socket() failed, errno %d", errno);

	return sock;
}

static int set_zerocopy(int sock, int val)
{
	return zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ZEROCOPY, &val, sizeof(val));
}

static int get_zerocopy(int sock)
{
	net_socklen_t optlen = sizeof(int);
	int val = -1;
	int ret;

	ret = zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ZEROCOPY, &val, &optlen);
	zassert_equal(ret, 0, "getsockopt() failed, errno %d", errno);
	zexpect_equal(optlen, sizeof(int));

	return val;
}

static void check_option(int sock)
{
	short half = 1;
	int val = 1;
	int ret;

	zexpect_equal(get_zerocopy(sock), 0, "option set by default");

	zexpect_equal(set_zerocopy(sock, 1), 0, "errno %d", errno);
	zexpect_equal(get_zerocopy(sock), 1);
	zexpect_equal(set_zerocopy(sock, 0), 0, "errno %d", errno);
	zexpect_equal(get_zerocopy(sock), 0);

	errno = 0;
	zexpect_equal(set_zerocopy(sock, 2), -1);
	zexpect_equal(errno, EINVAL);
	errno = 0;
	zexpect_equal(set_zerocopy(sock, -1), -1);
	zexpect_equal(errno, EINVAL);

	errno = 0;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ZEROCOPY, &half, sizeof(half));
	zexpect_equal(ret, -1);
	zexpect_equal(errno, EINVAL);

	errno = 0;
	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ZEROCOPY, NULL, sizeof(val));
	zexpect_equal(ret, -1);
	zexpect_equal(errno, EINVAL);

	zexpect_equal(get_zerocopy(sock), 0, "a failed set changed the option");
}

ZTEST(net_socket_zerocopy, test_option_supported)
{
	static const struct {
		net_sa_family_t family;
		enum net_sock_type type;
		int proto;
	} socks[] = {
		{NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP},
		{NET_AF_INET6, NET_SOCK_DGRAM, NET_IPPROTO_UDP},
		{NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP},
		{NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP},
		{NET_AF_PACKET, NET_SOCK_RAW, NET_ETH_PTYPE_ALL},
		{NET_AF_PACKET, NET_SOCK_DGRAM, NET_ETH_PTYPE_ALL},
	};

	ARRAY_FOR_EACH(socks, i) {
		int proto = socks[i].family == NET_AF_PACKET ? net_htons(socks[i].proto)
							     : socks[i].proto;
		int sock = zsock_socket(socks[i].family, socks[i].type, proto);

		zassert_true(sock >= 0, "socket %zu: errno %d", i, errno);
		check_option(sock);
		zexpect_equal(zsock_close(sock), 0);
	}
}

ZTEST(net_socket_zerocopy, test_option_unsupported)
{
	net_socklen_t optlen = sizeof(int);
	int val = -1;
	int sock;

	sock = zsock_socket(NET_AF_INET, NET_SOCK_RAW, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "socket() failed, errno %d", errno);

	errno = 0;
	zexpect_equal(set_zerocopy(sock, 1), -1);
	zexpect_equal(errno, EOPNOTSUPP, "errno %d", errno);
	errno = 0;
	zexpect_equal(set_zerocopy(sock, 0), -1);
	zexpect_equal(errno, EOPNOTSUPP, "errno %d", errno);

	zexpect_equal(zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ZEROCOPY, &val, &optlen),
		      0);
	zexpect_equal(val, 0);

	/* Nothing ever reaches its error queue */
	expect_empty(sock);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_getsockopt_short)
{
	net_socklen_t optlen = sizeof(int) - 1;
	int sock = udp_socket(NET_AF_INET);
	int val = 0;

	errno = 0;
	zexpect_equal(zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ZEROCOPY, &val, &optlen),
		      -1);
	zexpect_equal(errno, EINVAL, "errno %d", errno);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_empty_does_not_block)
{
	int sock = udp_socket(NET_AF_INET6);
	struct net_msghdr msg = {0};
	int64_t start = k_uptime_get();
	char buf[4];

	/* A blocking socket, and no ZSOCK_MSG_DONTWAIT */
	expect_empty(sock);

	errno = 0;
	zexpect_equal(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_ERRQUEUE), -1);
	zexpect_equal(errno, EAGAIN, "errno %d", errno);

	errno = 0;
	zexpect_equal(zsock_recvmsg(sock, &msg, ZSOCK_MSG_ERRQUEUE), -1);
	zexpect_equal(errno, EAGAIN, "errno %d", errno);

	zexpect_true(k_uptime_get() - start < 500, "a read from the error queue blocked");

	zexpect_equal(zsock_close(sock), 0);
}

static void check_notif_format(int sock, net_sa_family_t family)
{
	struct notif_read r;
	size_t len;
	int level;
	int type;

	if (family == NET_AF_INET) {
		len = EE_LEN_V4;
		level = NET_IPPROTO_IP;
		type = ZSOCK_IP_RECVERR;
	} else if (family == NET_AF_INET6) {
		len = EE_LEN_V6;
		level = NET_IPPROTO_IPV6;
		type = ZSOCK_IPV6_RECVERR;
	} else {
		len = EE_LEN_PACKET;
		level = ZSOCK_SOL_PACKET;
		type = ZSOCK_PACKET_TX_TIMESTAMP;
	}

	zassert_true(queue_notif(sock, 5, 9, true));
	zassert_true(queue_notif(sock, 20, 20, false));

	zassert_equal(read_notif(sock, NET_CMSG_SPACE(EE_LEN_V6), &r), 0, "errno %d", errno);
	zexpect_equal(r.flags, ZSOCK_MSG_ERRQUEUE, "flags 0x%x", r.flags);
	zexpect_equal(r.namelen, 0, "namelen %u", r.namelen);
	zexpect_equal(r.level, level, "level %d", r.level);
	zexpect_equal(r.type, type, "type %d", r.type);
	zexpect_equal(r.cmsg_len, NET_CMSG_LEN(len), "cmsg_len %zu", r.cmsg_len);
	zexpect_equal(r.controllen, NET_CMSG_SPACE(len), "controllen %zu", r.controllen);
	zexpect_equal(r.ee.ee_errno, 0);
	zexpect_equal(r.ee.ee_origin, ZSOCK_SO_EE_ORIGIN_ZEROCOPY);
	zexpect_equal(r.ee.ee_type, 0);
	zexpect_equal(r.ee.ee_code, ZSOCK_SO_EE_CODE_ZEROCOPY_COPIED);
	zexpect_equal(r.ee.ee_pad, 0);
	zexpect_equal(r.ee.ee_info, 5);
	zexpect_equal(r.ee.ee_data, 9);

	for (size_t i = 0; i < len - sizeof(r.ee); i++) {
		zexpect_equal(r.offender[i], 0, "offender byte %zu is 0x%02x", i, r.offender[i]);
	}

	expect_notif(sock, 20, 20, false);
	expect_empty(sock);
}

ZTEST(net_socket_zerocopy, test_notif_ipv4)
{
	int sock = udp_socket(NET_AF_INET);

	check_notif_format(sock, NET_AF_INET);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_notif_ipv6)
{
	int sock = udp_socket(NET_AF_INET6);

	check_notif_format(sock, NET_AF_INET6);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_notif_tcp)
{
	int sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);

	zassert_true(sock >= 0, "socket() failed, errno %d", errno);
	check_notif_format(sock, NET_AF_INET);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_notif_packet)
{
	int sock = zsock_socket(NET_AF_PACKET, NET_SOCK_RAW, net_htons(NET_ETH_PTYPE_ALL));

	zassert_true(sock >= 0, "socket() failed, errno %d", errno);
	check_notif_format(sock, NET_AF_PACKET);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_merge)
{
	int sock = udp_socket(NET_AF_INET);

	/* Adjacent ranges merge, each merged notification is freed at once */
	for (uint32_t id = 0; id < NOTIF_COUNT + 3; id++) {
		zassert_true(queue_notif(sock, id, id, false), "no notification for id %u", id);
	}

	zexpect_equal(count_free_notifs(), NOTIF_COUNT - 1, "merged notifications not freed");

	/* Copied and not copied stay apart, as do ranges with a gap */
	zassert_true(queue_notif(sock, NOTIF_COUNT + 3, NOTIF_COUNT + 4, true));
	zassert_true(queue_notif(sock, NOTIF_COUNT + 5, NOTIF_COUNT + 5, false));
	zassert_true(queue_notif(sock, NOTIF_COUNT + 7, NOTIF_COUNT + 7, false));
	/* Only the tail is merged into */
	zassert_true(queue_notif(sock, NOTIF_COUNT + 6, NOTIF_COUNT + 6, false));

	expect_notif(sock, 0, NOTIF_COUNT + 2, false);
	expect_notif(sock, NOTIF_COUNT + 3, NOTIF_COUNT + 4, true);
	expect_notif(sock, NOTIF_COUNT + 5, NOTIF_COUNT + 5, false);
	expect_notif(sock, NOTIF_COUNT + 7, NOTIF_COUNT + 7, false);
	expect_notif(sock, NOTIF_COUNT + 6, NOTIF_COUNT + 6, false);
	expect_empty(sock);

	zexpect_equal(count_free_notifs(), NOTIF_COUNT);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_merge_wraps)
{
	int sock = udp_socket(NET_AF_INET);

	/* Ids wrap around, and a range can wrap */
	zassert_true(queue_notif(sock, UINT32_MAX - 1, UINT32_MAX, false));
	zassert_true(queue_notif(sock, 0, 1, false));
	expect_notif(sock, UINT32_MAX - 1, 1, false);

	/* A range stays below 2^32 ids. 0 to UINT32_MAX - 1 is 2^32 - 1 ids. */
	zassert_true(queue_notif(sock, 0, UINT32_MAX - 2, false));
	zassert_true(queue_notif(sock, UINT32_MAX - 1, UINT32_MAX - 1, false));
	zassert_true(queue_notif(sock, UINT32_MAX, UINT32_MAX, false));
	expect_notif(sock, 0, UINT32_MAX - 1, false);
	expect_notif(sock, UINT32_MAX, UINT32_MAX, false);
	expect_empty(sock);

	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_control_too_small)
{
	struct notif_read r;
	int sock = udp_socket(NET_AF_INET6);

	zassert_true(queue_notif(sock, 1, 1, false));
	zassert_true(queue_notif(sock, 3, 3, false));
	zassert_true(queue_notif(sock, 5, 5, false));
	zassert_true(queue_notif(sock, 7, 7, false));

	/* No room, the notification is lost */
	zassert_equal(read_notif(sock, 0, &r), 0, "errno %d", errno);
	zexpect_equal(r.flags, ZSOCK_MSG_ERRQUEUE | ZSOCK_MSG_CTRUNC, "flags 0x%x", r.flags);
	zexpect_equal(r.controllen, 0);

	zassert_equal(read_notif(sock, NET_CMSG_LEN(EE_LEN_V6) - 1, &r), 0, "errno %d", errno);
	zexpect_equal(r.flags, ZSOCK_MSG_ERRQUEUE | ZSOCK_MSG_CTRUNC, "flags 0x%x", r.flags);
	zexpect_equal(r.controllen, 0);

	/* Just enough room */
	zassert_equal(read_notif(sock, NET_CMSG_LEN(EE_LEN_V6), &r), 0, "errno %d", errno);
	zexpect_equal(r.flags, ZSOCK_MSG_ERRQUEUE, "flags 0x%x", r.flags);
	zexpect_equal(r.controllen, NET_CMSG_LEN(EE_LEN_V6));
	zexpect_equal(r.ee.ee_info, 5);

	/* recv() has no room either */
	zexpect_equal(zsock_recv(sock, NULL, 0, ZSOCK_MSG_ERRQUEUE), 0, "errno %d", errno);

	expect_empty(sock);
	zexpect_equal(count_free_notifs(), NOTIF_COUNT);
	zexpect_equal(zsock_close(sock), 0);
}

ZTEST(net_socket_zerocopy, test_budget)
{
	int sock = udp_socket(NET_AF_INET);
	int sock2 = udp_socket(NET_AF_INET6);
	int queued = 0;

	/* All sockets share the notifications */
	while (queue_notif(queued % 2 ? sock2 : sock, 2 * queued, 2 * queued, false)) {
		queued++;
		zassert_true(queued <= NOTIF_COUNT, "more notifications than configured");
	}

	zexpect_equal(queued, NOTIF_COUNT);

	/* Reading one makes room for one */
	expect_notif(sock, 0, 0, false);
	zexpect_true(queue_notif(sock, 1000, 1000, false));
	zexpect_false(queue_notif(sock, 2000, 2000, false));

	/* Closing a socket frees what it has queued */
	zexpect_equal(zsock_close(sock), 0);
	zexpect_equal(count_free_notifs(), NOTIF_COUNT / 2);
	zexpect_equal(zsock_close(sock2), 0);
	zexpect_equal(count_free_notifs(), NOTIF_COUNT);
}

static int poll_one(int sock, short events, int timeout, short *revents)
{
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = events,
	};
	int ret;

	ret = zsock_poll(&pfd, 1, timeout);
	*revents = pfd.revents;

	return ret;
}

ZTEST(net_socket_zerocopy, test_poll_reports_pollerr)
{
	int sock = udp_socket(NET_AF_INET);
	short revents = 0;

	zexpect_equal(poll_one(sock, 0, 0, &revents), 0, "revents 0x%x", revents);
	zexpect_equal(poll_one(sock, ZSOCK_POLLIN, 0, &revents), 0, "revents 0x%x", revents);

	zassert_true(queue_notif(sock, 0, 0, false));
	zassert_true(queue_notif(sock, 2, 2, false));

	/* POLLERR is reported without being asked for */
	zexpect_equal(poll_one(sock, 0, 0, &revents), 1);
	zexpect_equal(revents, ZSOCK_POLLERR, "revents 0x%x", revents);
	zexpect_equal(poll_one(sock, ZSOCK_POLLIN, 0, &revents), 1);
	zexpect_equal(revents, ZSOCK_POLLERR, "revents 0x%x", revents);
	zexpect_equal(poll_one(sock, ZSOCK_POLLIN | ZSOCK_POLLOUT, 0, &revents), 1);
	zexpect_equal(revents, ZSOCK_POLLERR | ZSOCK_POLLOUT, "revents 0x%x", revents);

	/* Until the last notification is read */
	expect_notif(sock, 0, 0, false);
	zexpect_equal(poll_one(sock, 0, 0, &revents), 1);
	zexpect_equal(revents, ZSOCK_POLLERR, "revents 0x%x", revents);

	expect_notif(sock, 2, 2, false);
	zexpect_equal(poll_one(sock, ZSOCK_POLLIN, 0, &revents), 0, "revents 0x%x", revents);

	/* A failed poll() leaves no stale state: another one waits */
	zexpect_equal(poll_one(sock, ZSOCK_POLLIN, 50, &revents), 0, "revents 0x%x", revents);

	zexpect_equal(zsock_close(sock), 0);
}

static int wake_sock;

static void queue_later(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)queue_notif(wake_sock, 42, 42, false);
}

static K_WORK_DELAYABLE_DEFINE(queue_later_work, queue_later);

static void check_poll_wakes(int sock, short events, short expected)
{
	int64_t start;
	short revents = 0;
	int ret;

	wake_sock = sock;
	k_work_schedule(&queue_later_work, K_MSEC(WAKE_DELAY_MS));

	start = k_uptime_get();
	ret = poll_one(sock, events, POLL_TIMEOUT_MS, &revents);

	zexpect_equal(ret, 1, "poll() did not wake, revents 0x%x", revents);
	zexpect_equal(revents, expected, "revents 0x%x", revents);
	zexpect_true(k_uptime_get() - start < POLL_TIMEOUT_MS / 2, "woken late");

	(void)k_work_cancel_delayable(&queue_later_work);
	expect_notif(sock, 42, 42, false);
}

ZTEST(net_socket_zerocopy, test_poll_wakes)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT),
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};
	int sock = udp_socket(NET_AF_INET);
	int listener;
	int client;
	int server;

	check_poll_wakes(sock, 0, ZSOCK_POLLERR);
	check_poll_wakes(sock, ZSOCK_POLLIN, ZSOCK_POLLERR);
	zexpect_equal(zsock_close(sock), 0);

	/* A TCP connection waiting for data, and a listener waiting for one */
	listener = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(listener >= 0, "socket() failed, errno %d", errno);
	zassert_equal(zsock_bind(listener, (struct net_sockaddr *)&addr, sizeof(addr)), 0,
		      "errno %d", errno);
	zassert_equal(zsock_listen(listener, 1), 0, "errno %d", errno);

	check_poll_wakes(listener, ZSOCK_POLLIN, ZSOCK_POLLERR);

	client = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(client >= 0, "socket() failed, errno %d", errno);
	zassert_equal(zsock_connect(client, (struct net_sockaddr *)&addr, sizeof(addr)), 0,
		      "errno %d", errno);
	server = zsock_accept(listener, NULL, NULL);
	zassert_true(server >= 0, "accept() failed, errno %d", errno);

	check_poll_wakes(server, ZSOCK_POLLIN, ZSOCK_POLLERR);

	zexpect_equal(zsock_close(client), 0);
	zexpect_equal(zsock_close(server), 0);
	zexpect_equal(zsock_close(listener), 0);
}

ZTEST(net_socket_zerocopy, test_accept_inherits)
{
	struct net_sockaddr_in6 addr = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(SERVER_PORT + 1),
		.sin6_addr = NET_IN6ADDR_LOOPBACK_INIT,
	};
	int listener;

	listener = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(listener >= 0, "socket() failed, errno %d", errno);
	zassert_equal(zsock_bind(listener, (struct net_sockaddr *)&addr, sizeof(addr)), 0,
		      "errno %d", errno);
	zassert_equal(zsock_listen(listener, 2), 0, "errno %d", errno);

	for (int val = 0; val <= 1; val++) {
		int client;
		int server;

		zassert_equal(set_zerocopy(listener, val), 0, "errno %d", errno);

		client = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
		zassert_true(client >= 0, "socket() failed, errno %d", errno);
		zassert_equal(zsock_connect(client, (struct net_sockaddr *)&addr, sizeof(addr)), 0,
			      "errno %d", errno);
		server = zsock_accept(listener, NULL, NULL);
		zassert_true(server >= 0, "accept() failed, errno %d", errno);

		zexpect_equal(get_zerocopy(server), val);
		zexpect_equal(get_zerocopy(client), 0);

		/* The accepted socket has its own, empty, queue */
		expect_empty(server);
		zassert_true(queue_notif(server, 7, 7, false));
		expect_empty(listener);
		expect_notif(server, 7, 7, false);

		zexpect_equal(zsock_close(client), 0);
		zexpect_equal(zsock_close(server), 0);
	}

	zexpect_equal(zsock_close(listener), 0);
}

ZTEST(net_socket_zerocopy, test_data_unaffected)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SERVER_PORT + 2),
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};
	net_socklen_t optlen = sizeof(int);
	int sock = udp_socket(NET_AF_INET);
	int sender = udp_socket(NET_AF_INET);
	char buf[8] = {0};
	short revents = 0;
	int err = -1;

	zassert_equal(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)), 0, "errno %d",
		      errno);
	zassert_equal(
		zsock_sendto(sender, "data", 4, 0, (struct net_sockaddr *)&addr, sizeof(addr)), 4,
		"errno %d", errno);
	zassert_equal(poll_one(sock, ZSOCK_POLLIN, POLL_TIMEOUT_MS, &revents), 1, "no data");

	zassert_true(queue_notif(sock, 3, 3, false));

	zexpect_equal(poll_one(sock, ZSOCK_POLLIN, 0, &revents), 1);
	zexpect_equal(revents, ZSOCK_POLLIN | ZSOCK_POLLERR, "revents 0x%x", revents);

	/* An ordinary read returns data and leaves the error queue alone */
	zexpect_equal(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT), 4, "errno %d", errno);
	zexpect_mem_equal(buf, "data", 4);

	zexpect_equal(zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &err, &optlen), 0);
	zexpect_equal(err, 0, "SO_ERROR %d", err);

	expect_notif(sock, 3, 3, false);
	zexpect_equal(zsock_close(sender), 0);
	zexpect_equal(zsock_close(sock), 0);
}

static ZTEST_BMEM struct {
	ssize_t ret;
	int err;
	int flags;
	size_t controllen;
	size_t iov_len;
	char data[4];
	struct net_sock_extended_err ee;
} user_result;

static K_THREAD_STACK_DEFINE(user_stack, 2048);
static struct k_thread user_thread;

static void user_read(void *p1, void *p2, void *p3)
{
	uint8_t control[NET_CMSG_SPACE(EE_LEN_V4)] __aligned(8) = {0};
	char data[4] = {'a', 'b', 'c', 'd'};
	struct net_iovec iov = {
		.iov_base = data,
		.iov_len = sizeof(data),
	};
	struct net_msghdr msg = {0};
	struct net_cmsghdr *cmsg;
	int sock = POINTER_TO_INT(p1);
	bool with_iov = POINTER_TO_INT(p2) != 0;

	ARG_UNUSED(p3);

	/* An error queue read needs no buffer for data, and leaves one alone */
	if (with_iov) {
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
	}

	msg.msg_control = control;
	msg.msg_controllen = sizeof(control);

	user_result.ret = zsock_recvmsg(sock, &msg, ZSOCK_MSG_ERRQUEUE);
	user_result.err = errno;
	user_result.flags = msg.msg_flags;
	user_result.controllen = msg.msg_controllen;
	user_result.iov_len = iov.iov_len;
	memcpy(user_result.data, data, sizeof(data));

	cmsg = NET_CMSG_FIRSTHDR(&msg);
	if (cmsg != NULL) {
		memcpy(&user_result.ee, NET_CMSG_DATA(cmsg), sizeof(user_result.ee));
	}
}

static void run_user_read(int sock, bool with_iov)
{
	memset(&user_result, 0, sizeof(user_result));

	k_thread_create(&user_thread, user_stack, K_THREAD_STACK_SIZEOF(user_stack), user_read,
			INT_TO_POINTER(sock), INT_TO_POINTER(with_iov), NULL, K_PRIO_PREEMPT(1),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	zassert_equal(k_thread_join(&user_thread, K_SECONDS(5)), 0, "user thread hung");
}

ZTEST(net_socket_zerocopy, test_user_mode_read)
{
	int sock = udp_socket(NET_AF_INET);

	for (int with_iov = 0; with_iov <= 1; with_iov++) {
		zassert_true(queue_notif(sock, 11, 12, true));

		run_user_read(sock, with_iov);
		zexpect_equal(user_result.ret, 0, "recvmsg() %d, errno %d", (int)user_result.ret,
			      user_result.err);
		zexpect_equal(user_result.flags, ZSOCK_MSG_ERRQUEUE, "flags 0x%x",
			      user_result.flags);
		zexpect_equal(user_result.controllen, NET_CMSG_SPACE(EE_LEN_V4));
		zexpect_equal(user_result.ee.ee_origin, ZSOCK_SO_EE_ORIGIN_ZEROCOPY);
		zexpect_equal(user_result.ee.ee_code, ZSOCK_SO_EE_CODE_ZEROCOPY_COPIED);
		zexpect_equal(user_result.ee.ee_info, 11);
		zexpect_equal(user_result.ee.ee_data, 12);
		zexpect_equal(user_result.iov_len, 4);
		zexpect_mem_equal(user_result.data, "abcd", 4);

		run_user_read(sock, with_iov);
		zexpect_equal(user_result.ret, -1);
		zexpect_equal(user_result.err, EAGAIN, "errno %d", user_result.err);
	}

	zexpect_equal(zsock_close(sock), 0);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Every test leaves all notifications free */
	zassert_equal(count_free_notifs(), NOTIF_COUNT, "notifications leaked");
}

ZTEST_SUITE(net_socket_zerocopy, NULL, NULL, NULL, after, NULL);
