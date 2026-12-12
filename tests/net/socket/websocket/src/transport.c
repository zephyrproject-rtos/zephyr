/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/net/socket.h>
#include <zephyr/net/websocket.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/ztest.h>

/* Transport mock whose poll_prepare returns -EXDEV, as an offloaded socket's
 * does. poll() on a websocket registered over it goes through the websocket
 * poll offload wrapper, which then calls poll_offload here. It also knows its
 * own and its peer's address, the way a connected TCP socket does.
 */

static const struct net_sockaddr_in local_addr = {
	.sin_family = NET_AF_INET,
	.sin_port = net_htons(8080),
	.sin_addr = {{{192, 0, 2, 1}}},
};

static const struct net_sockaddr_in peer_addr = {
	.sin_family = NET_AF_INET,
	.sin_port = net_htons(49152),
	.sin_addr = {{{192, 0, 2, 2}}},
};

static bool offload_connected;
static bool offload_poll_called;
static int offload_poll_nfds;
static int ws_sock = -1;

/* A second mock socket, registered from inside offload_close() */
static bool register_on_close;
static bool registered_on_close;
static int second_sock = -1;
static int second_ws_sock = -1;

static int offload_close(void *obj, int fd)
{
	static uint8_t second_recv_buf[32];

	ARG_UNUSED(obj);
	ARG_UNUSED(fd);

	/* websocket_unregister() closes the real socket after the close of
	 * the websocket released the context. Register a new websocket here,
	 * as another thread could do at that time.
	 */
	if (register_on_close) {
		register_on_close = false;
		registered_on_close = true;
		second_ws_sock =
			websocket_register(second_sock, second_recv_buf, sizeof(second_recv_buf));
	}

	return 0;
}

static int offload_poll_prepare(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev,
				struct k_poll_event *pev_end)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(pfd);
	ARG_UNUSED(pev);
	ARG_UNUSED(pev_end);

	return -EXDEV;
}

static int offload_poll_offload(void *obj, struct zvfs_pollfd *fds, int nfds, int timeout)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(fds);
	ARG_UNUSED(timeout);

	offload_poll_nfds = nfds;
	offload_poll_called = true;

	return 0;
}

/* Accept the CLOSE frame sent when the websocket is closed. */
static ssize_t offload_sendmsg(void *obj, const struct net_msghdr *msg, int flags)
{
	ssize_t len = 0;

	ARG_UNUSED(obj);
	ARG_UNUSED(flags);

	for (size_t i = 0; i < msg->msg_iovlen; i++) {
		len += msg->msg_iov[i].iov_len;
	}

	return len;
}

static int copy_addr(const struct net_sockaddr_in *src, struct net_sockaddr *addr,
		     net_socklen_t *addrlen)
{
	/* A short buffer gets a truncated address, as from a real socket. */
	memcpy(addr, src, MIN(*addrlen, sizeof(*src)));
	*addrlen = sizeof(*src);

	return 0;
}

static int offload_getpeername(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	ARG_UNUSED(obj);

	if (!offload_connected) {
		errno = ENOTCONN;
		return -1;
	}

	return copy_addr(&peer_addr, addr, addrlen);
}

static int offload_getsockname(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	ARG_UNUSED(obj);

	return copy_addr(&local_addr, addr, addrlen);
}

static const struct socket_op_vtable offload_fd_op_vtable = {
	.fd_vtable = {
			.close2 = offload_close,
			.poll_prepare = offload_poll_prepare,
			.poll_offload = offload_poll_offload,
		},
	.sendmsg = offload_sendmsg,
	.getpeername = offload_getpeername,
	.getsockname = offload_getsockname,
};

static void prepare_fds(struct zsock_pollfd *fds, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		fds[i].fd = -1;
		fds[i].events = 0;
		fds[i].revents = 0;
	}

	fds[0].fd = ws_sock;
	fds[0].events = ZSOCK_POLLOUT;
}

/* Up to CONFIG_ZVFS_POLL_MAX entries reach the offloaded poll. */
ZTEST(net_websocket_transport, test_poll_max_nfds)
{
	struct zsock_pollfd fds[CONFIG_ZVFS_POLL_MAX];
	int ret;

	prepare_fds(fds, ARRAY_SIZE(fds));

	ret = zsock_poll(fds, ARRAY_SIZE(fds), 0);
	zassert_equal(ret, 0, "poll() failed (%d, errno %d)", ret, errno);
	zassert_true(offload_poll_called, "Offloaded poll was not called");
	zassert_equal(offload_poll_nfds, ARRAY_SIZE(fds), "Wrong nfds passed to offload");
	zassert_equal(fds[0].fd, ws_sock, "Descriptor was not restored");
}

/* One entry more than CONFIG_ZVFS_POLL_MAX fails with EINVAL before the
 * offloaded poll is called or the caller's descriptors are touched.
 */
ZTEST(net_websocket_transport, test_poll_nfds_too_large)
{
	struct zsock_pollfd fds[CONFIG_ZVFS_POLL_MAX + 1];
	int ret;

	prepare_fds(fds, ARRAY_SIZE(fds));

	ret = zsock_poll(fds, ARRAY_SIZE(fds), 0);
	zassert_equal(ret, -1, "poll() should fail");
	zassert_equal(errno, EINVAL, "Wrong errno (%d)", errno);
	zassert_false(offload_poll_called, "Offloaded poll should not be called");
	zassert_equal(fds[0].fd, ws_sock, "Descriptor was modified");
}

/* getpeername() on a websocket answers with the peer of the socket under it. */
ZTEST(net_websocket_transport, test_getpeername)
{
	struct net_sockaddr_in addr = {0};
	net_socklen_t addrlen = sizeof(addr);
	int ret;

	ret = zsock_getpeername(ws_sock, (struct net_sockaddr *)&addr, &addrlen);
	zassert_equal(ret, 0, "getpeername() failed (%d, errno %d)", ret, errno);
	zassert_equal(addrlen, sizeof(peer_addr), "Wrong address length");
	zassert_mem_equal(&addr, &peer_addr, sizeof(peer_addr), "Wrong peer address");
}

/* getsockname() on a websocket answers with the address of the socket under it. */
ZTEST(net_websocket_transport, test_getsockname)
{
	struct net_sockaddr_in addr = {0};
	net_socklen_t addrlen = sizeof(addr);
	int ret;

	ret = zsock_getsockname(ws_sock, (struct net_sockaddr *)&addr, &addrlen);
	zassert_equal(ret, 0, "getsockname() failed (%d, errno %d)", ret, errno);
	zassert_equal(addrlen, sizeof(local_addr), "Wrong address length");
	zassert_mem_equal(&addr, &local_addr, sizeof(local_addr), "Wrong local address");
}

/* An error of the socket under the websocket reaches the caller. */
ZTEST(net_websocket_transport, test_getpeername_error)
{
	struct net_sockaddr_in addr = {0};
	net_socklen_t addrlen = sizeof(addr);
	int ret;

	/* The peer is gone */
	offload_connected = false;

	ret = zsock_getpeername(ws_sock, (struct net_sockaddr *)&addr, &addrlen);
	zassert_equal(ret, -1, "getpeername() should fail");
	zassert_equal(errno, ENOTCONN, "Wrong errno (%d)", errno);
}

/* A websocket registered while websocket_unregister() closes the real socket
 * of an old one takes the context of the old one. websocket_unregister() of
 * the old websocket must not change that context.
 */
ZTEST(net_websocket_transport, test_register_during_unregister)
{
	static int second_obj;
	void *old_ctx;
	int ret;

	second_sock = zvfs_reserve_fd();
	zassert_true(second_sock >= 0, "zvfs_reserve_fd() failed (%d)", second_sock);

	zvfs_finalize_typed_fd(second_sock, &second_obj,
			       (const struct fd_op_vtable *)&offload_fd_op_vtable,
			       ZVFS_MODE_IFSOCK);

	old_ctx = zvfs_get_fd_obj(ws_sock, NULL, 0);
	register_on_close = true;

	ret = websocket_unregister(ws_sock);
	zassert_equal(ret, 0, "websocket_unregister() failed (%d)", ret);
	ws_sock = -1;
	zassert_true(registered_on_close, "The real socket was not closed");
	zassert_true(second_ws_sock >= 0, "websocket_register() failed (%d)", second_ws_sock);
	zassert_equal_ptr(zvfs_get_fd_obj(second_ws_sock, NULL, 0), old_ctx,
			  "The new websocket did not take the released context");

	ret = websocket_unregister(second_ws_sock);
	zassert_equal(ret, 0, "websocket_unregister() of the new websocket failed (%d)", ret);
	second_ws_sock = -1;
	second_sock = -1;
}

static void transport_before(void *fixture)
{
	static int offload_obj;
	static uint8_t recv_buf[32];
	int sock;

	ARG_UNUSED(fixture);

	offload_connected = true;
	offload_poll_called = false;
	offload_poll_nfds = 0;
	register_on_close = false;
	registered_on_close = false;
	second_sock = -1;
	second_ws_sock = -1;

	sock = zvfs_reserve_fd();
	zassert_true(sock >= 0, "zvfs_reserve_fd() failed (%d)", sock);

	zvfs_finalize_typed_fd(sock, &offload_obj,
			       (const struct fd_op_vtable *)&offload_fd_op_vtable,
			       ZVFS_MODE_IFSOCK);

	ws_sock = websocket_register(sock, recv_buf, sizeof(recv_buf));
	if (ws_sock < 0) {
		(void)zsock_close(sock);
	}

	zassert_true(ws_sock >= 0, "websocket_register() failed (%d)", ws_sock);
}

static void transport_after(void *fixture)
{
	ARG_UNUSED(fixture);

	register_on_close = false;
	registered_on_close = false;

	if (ws_sock >= 0) {
		(void)websocket_unregister(ws_sock);
		ws_sock = -1;
	}

	/* What a failed test_register_during_unregister() left open */
	if (second_ws_sock >= 0) {
		(void)zsock_close(second_ws_sock);
		second_ws_sock = -1;
	}

	if (second_sock >= 0) {
		(void)zsock_close(second_sock);
		second_sock = -1;
	}
}

ZTEST_SUITE(net_websocket_transport, NULL, NULL, transport_before, transport_after, NULL);
