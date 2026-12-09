/*
 * Copyright (c) 2026 Yunjie Ye
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "_main.h"

static void expect_int_opt(int sock, int optname, int expected)
{
	int value = -1;
	net_socklen_t len = sizeof(value);
	int res;

	res = zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, optname, &value, &len);
	zassert_equal(res, 0, "getsockopt(%d) failed: %d", optname, errno);
	zassert_equal(value, expected, "getsockopt(%d): expected %d, got %d",
		      optname, expected, value);
	zassert_equal(len, sizeof(value), "getsockopt(%d) changed optlen to %d",
		      optname, len);
}

ZTEST_USER_F(net_socketpair, test_getsockopt_so_type)
{
	expect_int_opt(fixture->sv[0], ZSOCK_SO_TYPE, NET_SOCK_STREAM);
}

ZTEST_USER_F(net_socketpair, test_getsockopt_so_error)
{
	expect_int_opt(fixture->sv[1], ZSOCK_SO_ERROR, 0);
}

ZTEST_USER_F(net_socketpair, test_getsockopt_so_protocol)
{
	expect_int_opt(fixture->sv[0], ZSOCK_SO_PROTOCOL, 0);
}

ZTEST_USER_F(net_socketpair, test_getsockopt_so_domain)
{
	expect_int_opt(fixture->sv[1], ZSOCK_SO_DOMAIN, NET_AF_UNIX);
}

ZTEST_USER_F(net_socketpair, test_getsockopt_wrong_optlen)
{
	int value = 0;
	net_socklen_t len;
	int res;

	len = sizeof(short);
	res = zsock_getsockopt(fixture->sv[0], ZSOCK_SOL_SOCKET,
			       ZSOCK_SO_TYPE, &value, &len);
	zassert_equal(res, -1, "getsockopt() with a short buffer should fail");
	zassert_equal(errno, EINVAL, "expected EINVAL, got %d", errno);

	len = sizeof(value) + 1;
	res = zsock_getsockopt(fixture->sv[0], ZSOCK_SOL_SOCKET,
			       ZSOCK_SO_TYPE, &value, &len);
	zassert_equal(res, -1, "getsockopt() with a large buffer should fail");
	zassert_equal(errno, EINVAL, "expected EINVAL, got %d", errno);
}

ZTEST_USER_F(net_socketpair, test_getsockopt_unsupported)
{
	int value = 0;
	net_socklen_t len = sizeof(value);
	int res;

	res = zsock_getsockopt(fixture->sv[0], ZSOCK_SOL_SOCKET,
			       ZSOCK_SO_RCVBUF, &value, &len);
	zassert_equal(res, -1, "an unsupported option should fail");
	zassert_equal(errno, ENOPROTOOPT, "expected ENOPROTOOPT, got %d", errno);

	res = zsock_getsockopt(fixture->sv[0], 0, ZSOCK_SO_TYPE, &value, &len);
	zassert_equal(res, -1, "a wrong level should fail");
	zassert_equal(errno, ENOPROTOOPT, "expected ENOPROTOOPT, got %d", errno);
}
