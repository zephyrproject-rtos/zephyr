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
			break;
		}

		k_sleep(K_MSEC(1));
	}

	k_thread_join(&thread, K_FOREVER);

	zassert_equal(ctx.res, BIG_MSG_LEN, "sendmsg() returned %zd", ctx.res);
	zassert_equal(got, BIG_MSG_LEN, "received %zu bytes", got);
	zassert_mem_equal(big_rx, big_tx, BIG_MSG_LEN, "wrong data");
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
