/*
 * Copyright (c) 2026 Yunjie Ye
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "_main.h"

ZTEST_USER_F(net_socketpair, test_recv_peek_is_rejected)
{
	char rx = 0;
	int res;

	res = zsock_send(fixture->sv[0], "x", 1, 0);
	zassert_equal(res, 1, "send() failed: %d", errno);

	res = zsock_recv(fixture->sv[1], &rx, 1, ZSOCK_MSG_PEEK);
	zassert_equal(res, -1, "recv() with MSG_PEEK should fail");
	zassert_equal(errno, EOPNOTSUPP, "expected EOPNOTSUPP, got %d", errno);

	/* The rejected call must leave the queued byte untouched. */
	res = zsock_recv(fixture->sv[1], &rx, 1, 0);
	zassert_equal(res, 1, "recv() failed: %d", errno);
	zassert_equal(rx, 'x', "unexpected byte: %c", rx);
}

ZTEST_USER_F(net_socketpair, test_recv_dontwait)
{
	char rx = 0;
	int res;

	res = zsock_recv(fixture->sv[1], &rx, 1, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, -1, "recv() on an empty socket should fail");
	zassert_equal(errno, EAGAIN, "expected EAGAIN, got %d", errno);

	res = zsock_send(fixture->sv[0], "x", 1, 0);
	zassert_equal(res, 1, "send() failed: %d", errno);

	res = zsock_recv(fixture->sv[1], &rx, 1, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, 1, "recv() failed: %d", errno);
	zassert_equal(rx, 'x', "unexpected byte: %c", rx);
}

ZTEST_USER_F(net_socketpair, test_recv_unsupported_flags)
{
	char rx = 0;
	int res;

	res = zsock_send(fixture->sv[0], "x", 1, 0);
	zassert_equal(res, 1, "send() failed: %d", errno);

	res = zsock_recv(fixture->sv[1], &rx, 1, ZSOCK_MSG_TRUNC);
	zassert_equal(res, -1, "recv() with an unsupported flag should fail");
	zassert_equal(errno, EOPNOTSUPP, "expected EOPNOTSUPP, got %d", errno);

	res = zsock_recv(fixture->sv[1], &rx, 1, 0);
	zassert_equal(res, 1, "recv() failed: %d", errno);
	zassert_equal(rx, 'x', "unexpected byte: %c", rx);
}

ZTEST_USER_F(net_socketpair, test_send_dontwait)
{
	char byte = 'x';
	int res;

	/* An empty socketpair accepts the byte without waiting. */
	res = zsock_send(fixture->sv[0], &byte, 1, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, 1, "send() failed: %d", errno);

	res = zsock_recv(fixture->sv[1], &byte, 1, 0);
	zassert_equal(res, 1, "recv() failed: %d", errno);

	/* A full peer buffer reports EAGAIN instead of waiting. */
	for (size_t i = 0; i < CONFIG_NET_SOCKETPAIR_BUFFER_SIZE; ++i) {
		res = zsock_send(fixture->sv[0], &byte, 1, 0);
		zassert_equal(res, 1, "send() failed: %d", errno);
	}

	res = zsock_send(fixture->sv[0], &byte, 1, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, -1, "send() on a full socket should fail");
	zassert_equal(errno, EAGAIN, "expected EAGAIN, got %d", errno);
}

ZTEST_USER_F(net_socketpair, test_send_unsupported_flags)
{
	char byte = 'x';
	char rx = 0;
	int res;

	res = zsock_send(fixture->sv[0], &byte, 1, ZSOCK_MSG_PEEK);
	zassert_equal(res, -1, "send() with an unsupported flag should fail");
	zassert_equal(errno, EOPNOTSUPP, "expected EOPNOTSUPP, got %d", errno);

	/* Nothing may have been queued. */
	res = zsock_recv(fixture->sv[1], &rx, 1, ZSOCK_MSG_DONTWAIT);
	zassert_equal(res, -1, "recv() should find no data");
	zassert_equal(errno, EAGAIN, "expected EAGAIN, got %d", errno);
}
