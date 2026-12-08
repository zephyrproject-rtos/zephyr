/*
 * Copyright (c) 2026 Yunjie Ye
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "_main.h"

#define SEND_MSG	"Hello, socketpair!"
#define SEND_MSG_LEN	(sizeof(SEND_MSG) - 1)
#define TAIL_MSG	"abcd"
#define TAIL_MSG_LEN	(sizeof(TAIL_MSG) - 1)

static uint8_t io_buf[CONFIG_NET_SOCKETPAIR_BUFFER_SIZE];

#define BIG_MSG_LEN 138

struct sendmsg_thread_ctx {
	int fd;
	struct net_msghdr msg;
	ssize_t res;
	struct k_sem done;
};

static void sendmsg_thread(void *p1, void *p2, void *p3)
{
	struct sendmsg_thread_ctx *ctx = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ctx->res = zsock_sendmsg(ctx->fd, &ctx->msg, 0);
	k_sem_give(&ctx->done);
}

K_THREAD_STACK_DEFINE(sendmsg_thread_stack, 1024);

static uint8_t big_tx[BIG_MSG_LEN];
static uint8_t big_rx[BIG_MSG_LEN];

ZTEST_F(net_socketpair, test_sendmsg_blocking_larger_than_buffer)
{
	struct net_iovec iov[] = {
		{ .iov_base = big_tx, .iov_len = 64 },
		{ .iov_base = &big_tx[64], .iov_len = BIG_MSG_LEN - 64 },
	};
	struct sendmsg_thread_ctx ctx = {
		.fd = fixture->sv[0],
		.msg = {
			.msg_iov = iov,
			.msg_iovlen = ARRAY_SIZE(iov),
		},
	};
	struct k_thread thread;
	size_t got = 0;
	int flags;
	ssize_t res;

	for (size_t i = 0; i < sizeof(big_tx); i++) {
		big_tx[i] = (uint8_t)i;
	}

	/* Read without blocking so a short send cannot hang the suite. */
	flags = zsock_fcntl(fixture->sv[1], ZVFS_F_GETFL, 0);
	zassert_not_equal(flags, -1, "fcntl(GETFL) failed: %d", errno);
	res = zsock_fcntl(fixture->sv[1], ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK);
	zassert_not_equal(res, -1, "fcntl(SETFL) failed: %d", errno);

	k_sem_init(&ctx.done, 0, 1);
	k_thread_create(&thread, sendmsg_thread_stack,
			K_THREAD_STACK_SIZEOF(sendmsg_thread_stack),
			sendmsg_thread, &ctx, NULL, NULL,
			K_PRIO_PREEMPT(0), 0, K_NO_WAIT);

	while (got < sizeof(big_rx)) {
		res = zsock_recv(fixture->sv[1], &big_rx[got], sizeof(big_rx) - got, 0);
		if (res > 0) {
			got += (size_t)res;
			continue;
		}

		zassert_true((res == -1) && (errno == EAGAIN), "recv() returned %zd", res);

		if (k_sem_count_get(&ctx.done) > 0) {
			/* The sender is finished; drain what it queued last. */
			while ((got < sizeof(big_rx)) &&
			       ((res = zsock_recv(fixture->sv[1], &big_rx[got],
						  sizeof(big_rx) - got, 0)) > 0)) {
				got += (size_t)res;
			}

			break;
		}

		k_sleep(K_MSEC(1));
	}

	k_thread_join(&thread, K_FOREVER);

	zassert_equal(ctx.res, BIG_MSG_LEN, "sendmsg() returned %zd", ctx.res);
	zassert_equal(got, BIG_MSG_LEN, "received %zu bytes", got);
	zassert_mem_equal(big_rx, big_tx, BIG_MSG_LEN, "wrong data");
}

struct recvmsg_thread_ctx {
	int fd;
	struct net_msghdr msg;
	ssize_t res;
	struct k_sem done;
};

static void recvmsg_thread(void *p1, void *p2, void *p3)
{
	struct recvmsg_thread_ctx *ctx = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ctx->res = zsock_recvmsg(ctx->fd, &ctx->msg, 0);
	k_sem_give(&ctx->done);
}

K_THREAD_STACK_DEFINE(recvmsg_thread_stack, 1024);

ZTEST_F(net_socketpair, test_sendmsg_recvmsg_scatter_gather)
{
	static const char part1[] = "Hello, ";
	static const char part2[] = "socketpair!";
	char rx1[4];
	char rx2[8];
	char rx3[16];
	struct net_iovec tx_iov[] = {
		{ .iov_base = (void *)part1, .iov_len = sizeof(part1) - 1 },
		{ .iov_base = (void *)part2, .iov_len = sizeof(part2) - 1 },
	};
	struct net_iovec rx_iov[] = {
		{ .iov_base = rx1, .iov_len = sizeof(rx1) },
		{ .iov_base = rx2, .iov_len = sizeof(rx2) },
		{ .iov_base = rx3, .iov_len = sizeof(rx3) },
	};
	struct net_msghdr tx_msg = {
		.msg_iov = tx_iov,
		.msg_iovlen = ARRAY_SIZE(tx_iov),
	};
	struct net_sockaddr_storage addr;
	struct net_sockaddr_storage control;
	struct net_msghdr rx_msg = {
		.msg_name = &addr,
		.msg_namelen = sizeof(addr),
		.msg_iov = rx_iov,
		.msg_iovlen = ARRAY_SIZE(rx_iov),
		.msg_control = &control,
		.msg_controllen = sizeof(control),
	};
	ssize_t res;

	memset(rx1, 0, sizeof(rx1));
	memset(rx2, 0, sizeof(rx2));
	memset(rx3, 0, sizeof(rx3));

	res = zsock_sendmsg(fixture->sv[0], &tx_msg, 0);
	zassert_equal(res, SEND_MSG_LEN, "sendmsg() returned %zd", res);

	res = zsock_recvmsg(fixture->sv[1], &rx_msg, 0);
	zassert_equal(res, SEND_MSG_LEN, "recvmsg() returned %zd", res);

	zassert_mem_equal(rx1, SEND_MSG, sizeof(rx1), "wrong data in iovec 0");
	zassert_mem_equal(rx2, &SEND_MSG[sizeof(rx1)], sizeof(rx2),
			  "wrong data in iovec 1");
	zassert_mem_equal(rx3, &SEND_MSG[sizeof(rx1) + sizeof(rx2)],
			  SEND_MSG_LEN - sizeof(rx1) - sizeof(rx2),
			  "wrong data in iovec 2");

	/* Connected PF_UNIX sockets have neither a peer address nor ancillary
	 * data.
	 */
	zassert_equal(rx_msg.msg_namelen, 0, "unexpected peer address");
	zassert_equal(rx_msg.msg_controllen, 0, "unexpected ancillary data");
	zassert_equal(rx_msg.msg_flags, 0, "unexpected message flags");
}

ZTEST_F(net_socketpair, test_sendmsg_recvmsg_zero_length_iov)
{
	char rx1[3];
	char rx2[3];
	struct net_iovec tx_iov[] = {
		{ .iov_base = NULL, .iov_len = 0 },
		{ .iov_base = (void *)SEND_MSG, .iov_len = 6 },
		{ .iov_base = NULL, .iov_len = 0 },
	};
	struct net_iovec rx_iov[] = {
		{ .iov_base = NULL, .iov_len = 0 },
		{ .iov_base = rx1, .iov_len = sizeof(rx1) },
		{ .iov_base = NULL, .iov_len = 0 },
		{ .iov_base = rx2, .iov_len = sizeof(rx2) },
		{ .iov_base = NULL, .iov_len = 0 },
	};
	struct net_msghdr tx_msg = {
		.msg_iov = tx_iov,
		.msg_iovlen = ARRAY_SIZE(tx_iov),
	};
	struct net_msghdr rx_msg = {
		.msg_iov = rx_iov,
		.msg_iovlen = ARRAY_SIZE(rx_iov),
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &tx_msg, 0);
	zassert_equal(res, 6, "sendmsg() returned %zd", res);

	res = zsock_recvmsg(fixture->sv[1], &rx_msg, 0);
	zassert_equal(res, 6, "recvmsg() returned %zd", res);

	zassert_mem_equal(rx1, SEND_MSG, sizeof(rx1), "wrong data in iovec 1");
	zassert_mem_equal(rx2, &SEND_MSG[sizeof(rx1)], sizeof(rx2),
			  "wrong data in iovec 3");
}

ZTEST_F(net_socketpair, test_recvmsg_leaves_excess_data_in_socket)
{
	char rx[4];
	struct net_iovec tx_iov[] = {
		{ .iov_base = (void *)SEND_MSG, .iov_len = SEND_MSG_LEN },
	};
	struct net_msghdr tx_msg = {
		.msg_iov = tx_iov,
		.msg_iovlen = ARRAY_SIZE(tx_iov),
	};
	struct net_iovec rx_iov[] = {
		{ .iov_base = rx, .iov_len = sizeof(rx) },
	};
	struct net_msghdr rx_msg = {
		.msg_iov = rx_iov,
		.msg_iovlen = ARRAY_SIZE(rx_iov),
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &tx_msg, 0);
	zassert_equal(res, SEND_MSG_LEN, "sendmsg() returned %zd", res);

	res = zsock_recvmsg(fixture->sv[1], &rx_msg, 0);
	zassert_equal(res, sizeof(rx), "recvmsg() returned %zd", res);
	zassert_mem_equal(rx, SEND_MSG, sizeof(rx), "wrong data");

	res = zsock_recv(fixture->sv[1], io_buf, sizeof(io_buf), 0);
	zassert_equal(res, SEND_MSG_LEN - sizeof(rx), "recv() returned %zd", res);
	zassert_mem_equal(io_buf, &SEND_MSG[sizeof(rx)], SEND_MSG_LEN - sizeof(rx),
			  "wrong data left in the socket");
}

/*
 * Twelve queued bytes end exactly on an iovec boundary. A blocking recvmsg()
 * must return them instead of waiting for the third iovec to fill.
 */
ZTEST_F(net_socketpair, test_recvmsg_stops_at_queued_data_boundary)
{
	char rx1[4];
	char rx2[8];
	char rx3[16];
	struct net_iovec rx_iov[] = {
		{ .iov_base = rx1, .iov_len = sizeof(rx1) },
		{ .iov_base = rx2, .iov_len = sizeof(rx2) },
		{ .iov_base = rx3, .iov_len = sizeof(rx3) },
	};
	struct recvmsg_thread_ctx ctx = {
		.fd = fixture->sv[1],
		.msg = {
			.msg_iov = rx_iov,
			.msg_iovlen = ARRAY_SIZE(rx_iov),
		},
	};
	struct k_thread thread;
	ssize_t res;

	k_sem_init(&ctx.done, 0, 1);
	memset(rx1, 0, sizeof(rx1));
	memset(rx2, 0, sizeof(rx2));
	memset(rx3, 0, sizeof(rx3));

	res = zsock_send(fixture->sv[0], "0123456789ab", 12, 0);
	zassert_equal(res, 12, "send() returned %zd", res);

	k_thread_create(&thread, recvmsg_thread_stack,
			K_THREAD_STACK_SIZEOF(recvmsg_thread_stack),
			recvmsg_thread, &ctx, NULL, NULL,
			K_PRIO_PREEMPT(0), 0, K_NO_WAIT);

	if (k_sem_take(&ctx.done, K_SECONDS(2)) != 0) {
		/* Complete the third iovec so the reader can finish, then fail. */
		res = zsock_send(fixture->sv[0], "0123456789abcdef", 16, 0);
		zassert_equal(res, 16, "send() returned %zd", res);
		zassert_ok(k_sem_take(&ctx.done, K_SECONDS(2)), "reader is still blocked");
		k_thread_join(&thread, K_FOREVER);
		zassert_true(false, "blocking recvmsg() waited for the third iovec");
	}

	k_thread_join(&thread, K_FOREVER);

	zassert_equal(ctx.res, 12, "recvmsg() returned %zd", ctx.res);
	zassert_mem_equal(rx1, "0123", sizeof(rx1), "wrong data in iovec 0");
	zassert_mem_equal(rx2, "456789ab", sizeof(rx2), "wrong data in iovec 1");
	zassert_equal(rx3[0], 0, "the third iovec was written");
}

ZTEST_F(net_socketpair, test_recvmsg_dontwait)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = 1 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	/* The socket stays blocking; MSG_DONTWAIT applies to this call only. */
	res = zsock_recvmsg(fixture->sv[1], &msg, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, -1, "recvmsg(MSG_DONTWAIT) should have failed");
	zassert_equal(errno, EAGAIN, "expected EAGAIN, got %d", errno);
}

ZTEST_F(net_socketpair, test_recvmsg_dontwait_with_data)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = 1 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_send(fixture->sv[0], "x", 1, 0);
	zassert_equal(res, 1, "send() returned %zd", res);

	res = zsock_recvmsg(fixture->sv[1], &msg, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, 1, "recvmsg() returned %zd", res);
	zassert_equal(io_buf[0], 'x', "wrong data");
}

ZTEST_F(net_socketpair, test_recvmsg_unsupported_flags)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = 1 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_send(fixture->sv[0], "x", 1, 0);
	zassert_equal(res, 1, "send() returned %zd", res);

	res = zsock_recvmsg(fixture->sv[1], &msg, ZSOCK_MSG_PEEK);
	zassert_equal(res, -1, "recvmsg(MSG_PEEK) should have failed");
	zassert_equal(errno, EOPNOTSUPP, "expected EOPNOTSUPP, got %d", errno);

	/* The rejected call did not consume the queued byte. */
	res = zsock_recvmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, 1, "recvmsg() returned %zd", res);
	zassert_equal(io_buf[0], 'x', "data was consumed by the rejected call");
}

ZTEST_F(net_socketpair, test_recvmsg_max_iovcnt)
{
	char rx[16];
	struct net_iovec iov[16];
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	for (size_t i = 0; i < ARRAY_SIZE(iov); i++) {
		iov[i].iov_base = &rx[i];
		iov[i].iov_len = 1;
	}

	res = zsock_send(fixture->sv[0], "0123456789abcdef", sizeof(rx), 0);
	zassert_equal(res, sizeof(rx), "send() returned %zd", res);

	res = zsock_recvmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, sizeof(rx), "recvmsg() returned %zd", res);
	zassert_mem_equal(rx, "0123456789abcdef", sizeof(rx), "wrong data");
}

ZTEST_F(net_socketpair, test_recvmsg_all_zero_length_iov)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = 0 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	struct net_iovec rx_iov[] = {
		{ .iov_base = io_buf, .iov_len = 1 },
	};
	struct net_msghdr rx_msg = {
		.msg_iov = rx_iov,
		.msg_iovlen = ARRAY_SIZE(rx_iov),
	};
	ssize_t res;

	res = zsock_send(fixture->sv[0], "x", 1, 0);
	zassert_equal(res, 1, "send() returned %zd", res);

	res = zsock_recvmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, 0, "recvmsg() with zero-length iovecs returned %zd", res);

	res = zsock_recvmsg(fixture->sv[1], &rx_msg, 0);
	zassert_equal(res, 1, "recvmsg() returned %zd", res);
	zassert_equal(io_buf[0], 'x', "data was consumed by the empty read");
}

ZTEST_F(net_socketpair, test_recvmsg_invalid_iovcnt)
{
	/* POSIX: msg_iovlen <= 0 or > IOV_MAX is EMSGSIZE */
	struct net_iovec iov[17] = {0};
	struct net_msghdr msg = {
		.msg_iov = iov,
	};
	ssize_t res;

	msg.msg_iovlen = 0;
	res = zsock_recvmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, -1, "recvmsg() with no iovecs should have failed");
	zassert_equal(errno, EMSGSIZE, "expected EMSGSIZE, got %d", errno);

	msg.msg_iovlen = ARRAY_SIZE(iov);
	res = zsock_recvmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, -1, "recvmsg() past IOV_MAX should have failed");
	zassert_equal(errno, EMSGSIZE, "expected EMSGSIZE, got %d", errno);
}

ZTEST_F(net_socketpair, test_recvmsg_iov_overflow)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = (size_t)-1 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_recvmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, -1, "recvmsg() with an overflowing length should have failed");
	zassert_equal(errno, EINVAL, "expected EINVAL, got %d", errno);
}

ZTEST_F(net_socketpair, test_recvmsg_nonblock_no_data)
{
	struct net_iovec rx_iov[] = {
		{ .iov_base = io_buf, .iov_len = sizeof(io_buf) },
	};
	struct net_msghdr rx_msg = {
		.msg_iov = rx_iov,
		.msg_iovlen = ARRAY_SIZE(rx_iov),
	};
	int flags;
	ssize_t res;

	flags = zsock_fcntl(fixture->sv[1], ZVFS_F_GETFL, 0);
	zassert_not_equal(flags, -1, "fcntl(GETFL) failed: %d", errno);

	res = zsock_fcntl(fixture->sv[1], ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK);
	zassert_not_equal(res, -1, "fcntl(SETFL) failed: %d", errno);

	res = zsock_recvmsg(fixture->sv[1], &rx_msg, 0);
	zassert_equal(res, -1, "recvmsg() should have failed");
	zassert_equal(errno, EAGAIN, "expected EAGAIN, got %d", errno);
}

ZTEST_F(net_socketpair, test_sendmsg_skips_zero_length_iov)
{
	struct net_iovec iov[] = {
		{ .iov_base = NULL, .iov_len = 0 },
		{ .iov_base = (void *)TAIL_MSG, .iov_len = TAIL_MSG_LEN },
		{ .iov_base = NULL, .iov_len = 0 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &msg, 0);
	zassert_equal(res, TAIL_MSG_LEN, "sendmsg() returned %zd", res);

	res = zsock_recv(fixture->sv[1], io_buf, sizeof(io_buf), 0);
	zassert_equal(res, TAIL_MSG_LEN, "recv() returned %zd", res);
	zassert_mem_equal(io_buf, TAIL_MSG, TAIL_MSG_LEN, "wrong data");
}

ZTEST_F(net_socketpair, test_sendmsg_invalid_iovcnt)
{
	/* POSIX: msg_iovlen <= 0 or > IOV_MAX is EMSGSIZE */
	struct net_iovec iov[17] = {0};
	struct net_msghdr msg = {
		.msg_iov = iov,
	};
	ssize_t res;

	msg.msg_iovlen = 0;
	res = zsock_sendmsg(fixture->sv[0], &msg, 0);
	zassert_equal(res, -1, "sendmsg() with no iovecs should have failed");
	zassert_equal(errno, EMSGSIZE, "expected EMSGSIZE, got %d", errno);

	msg.msg_iovlen = ARRAY_SIZE(iov);
	res = zsock_sendmsg(fixture->sv[0], &msg, 0);
	zassert_equal(res, -1, "sendmsg() past IOV_MAX should have failed");
	zassert_equal(errno, EMSGSIZE, "expected EMSGSIZE, got %d", errno);
}

ZTEST_F(net_socketpair, test_sendmsg_null_iov_base)
{
	struct net_iovec iov[] = {
		{ .iov_base = NULL, .iov_len = 4 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &msg, 0);
	zassert_equal(res, -1, "sendmsg() with a NULL base should have failed");
	zassert_equal(errno, EFAULT, "expected EFAULT, got %d", errno);
}

ZTEST_F(net_socketpair, test_sendmsg_iov_overflow)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = (size_t)-1 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &msg, 0);
	zassert_equal(res, -1, "sendmsg() with an overflowing length should have failed");
	zassert_equal(errno, EINVAL, "expected EINVAL, got %d", errno);
}

ZTEST_F(net_socketpair, test_sendmsg_nonblock_partial)
{
	const size_t fill_len = CONFIG_NET_SOCKETPAIR_BUFFER_SIZE - TAIL_MSG_LEN;
	struct net_iovec tx_iov[] = {
		{ .iov_base = (void *)TAIL_MSG, .iov_len = TAIL_MSG_LEN },
		{ .iov_base = (void *)SEND_MSG, .iov_len = SEND_MSG_LEN },
	};
	struct net_msghdr tx_msg = {
		.msg_iov = tx_iov,
		.msg_iovlen = ARRAY_SIZE(tx_iov),
	};
	int flags;
	ssize_t res;

	/* Leave just enough space for the first iovec. */
	memset(io_buf, 'f', fill_len);
	res = zsock_send(fixture->sv[0], io_buf, fill_len, 0);
	zassert_equal(res, fill_len, "send() returned %zd", res);

	flags = zsock_fcntl(fixture->sv[0], ZVFS_F_GETFL, 0);
	zassert_not_equal(flags, -1, "fcntl(GETFL) failed: %d", errno);

	res = zsock_fcntl(fixture->sv[0], ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK);
	zassert_not_equal(res, -1, "fcntl(SETFL) failed: %d", errno);

	res = zsock_sendmsg(fixture->sv[0], &tx_msg, 0);
	zassert_equal(res, TAIL_MSG_LEN, "sendmsg() returned %zd", res);

	res = zsock_recv(fixture->sv[1], io_buf, sizeof(io_buf), 0);
	zassert_equal(res, sizeof(io_buf), "recv() returned %zd", res);
	zassert_mem_equal(&io_buf[fill_len], TAIL_MSG, TAIL_MSG_LEN,
			  "wrong data at the end of the buffer");
}

ZTEST_F(net_socketpair, test_sendmsg_dontwait)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = 1 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	/* Fill the peer buffer; the socket itself stays blocking. */
	memset(io_buf, 'f', sizeof(io_buf));
	res = zsock_send(fixture->sv[0], io_buf, sizeof(io_buf), 0);
	zassert_equal(res, sizeof(io_buf), "send() returned %zd", res);

	res = zsock_sendmsg(fixture->sv[0], &msg, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, -1, "sendmsg(MSG_DONTWAIT) should have failed");
	zassert_equal(errno, EAGAIN, "expected EAGAIN, got %d", errno);
}

ZTEST_F(net_socketpair, test_sendmsg_dontwait_with_space)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = 1 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &msg, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, 1, "sendmsg(MSG_DONTWAIT) returned %zd", res);

	res = zsock_recv(fixture->sv[1], io_buf, 1, 0);
	zassert_equal(res, 1, "recv() returned %zd", res);
}

ZTEST_F(net_socketpair, test_sendmsg_max_iovcnt)
{
	static const char data[] = "0123456789abcdef";
	struct net_iovec iov[16];
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	BUILD_ASSERT(sizeof(data) - 1 == ARRAY_SIZE(iov));
	for (size_t i = 0; i < ARRAY_SIZE(iov); i++) {
		iov[i].iov_base = (void *)&data[i];
		iov[i].iov_len = 1;
	}

	res = zsock_sendmsg(fixture->sv[0], &msg, 0);
	zassert_equal(res, sizeof(data) - 1, "sendmsg() returned %zd", res);

	res = zsock_recv(fixture->sv[1], io_buf, sizeof(data) - 1, 0);
	zassert_equal(res, sizeof(data) - 1, "recv() returned %zd", res);
	zassert_mem_equal(io_buf, data, sizeof(data) - 1, "wrong data");
}

ZTEST_F(net_socketpair, test_sendmsg_all_zero_length_iov)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = 0 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &msg, 0);
	zassert_equal(res, 0, "sendmsg() with zero-length iovecs returned %zd", res);
}

ZTEST_F(net_socketpair, test_sendmsg_unsupported_flags)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = 1 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &msg, ZSOCK_MSG_PEEK);
	zassert_equal(res, -1, "sendmsg(MSG_PEEK) should have failed");
	zassert_equal(errno, EOPNOTSUPP, "expected EOPNOTSUPP, got %d", errno);
}

ZTEST_F(net_socketpair, test_sendmsg_invalid_args)
{
	struct net_msghdr tx_msg = {
		.msg_iov = NULL,
		.msg_iovlen = 1,
	};
	ssize_t res;

	res = zsock_sendmsg(fixture->sv[0], &tx_msg, 0);
	zassert_equal(res, -1, "sendmsg() with a NULL iovec array should have failed");
	zassert_equal(errno, ENOMEM, "expected ENOMEM, got %d", errno);
}

ZTEST_F(net_socketpair, test_recvmsg_invalid_args)
{
	struct net_msghdr rx_msg = {
		.msg_iov = NULL,
		.msg_iovlen = 1,
	};
	ssize_t res;

	res = zsock_recvmsg(fixture->sv[1], NULL, 0);
	zassert_equal(res, -1, "recvmsg(NULL) should have failed");
	zassert_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	res = zsock_recvmsg(fixture->sv[1], &rx_msg, 0);
	zassert_equal(res, -1, "recvmsg() with a NULL iovec array should have failed");
	zassert_equal(errno, ENOMEM, "expected ENOMEM, got %d", errno);
}

ZTEST_F(net_socketpair, test_recvmsg_null_iov_base)
{
	struct net_iovec iov[] = {
		{ .iov_base = NULL, .iov_len = 4 },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	res = zsock_recvmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, -1, "recvmsg() with a NULL base should have failed");
	zassert_equal(errno, EFAULT, "expected EFAULT, got %d", errno);
}

ZTEST_F(net_socketpair, test_recvmsg_eof_and_sendmsg_epipe)
{
	struct net_iovec iov[] = {
		{ .iov_base = io_buf, .iov_len = sizeof(io_buf) },
	};
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = ARRAY_SIZE(iov),
	};
	ssize_t res;

	zassert_ok(zsock_close(fixture->sv[0]));
	fixture->sv[0] = -1;

	res = zsock_recvmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, 0, "recvmsg() at EOF returned %zd", res);

	res = zsock_sendmsg(fixture->sv[1], &msg, 0);
	zassert_equal(res, -1, "sendmsg() to a closed peer should have failed");
	zassert_equal(errno, EPIPE, "expected EPIPE, got %d", errno);
}
