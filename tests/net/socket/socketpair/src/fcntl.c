/*
 * Copyright (c) 2020 Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "_main.h"

ZTEST_USER_F(net_socketpair, test_fcntl)
{
	int res;
	int flags;

	res = zsock_fcntl(fixture->sv[0], ZVFS_F_GETFL, 0);
	zassert_not_equal(res, -1, "zsock_fcntl(fixture->sv[0], ZVFS_F_GETFL) failed. errno: %d",
			  errno);

	flags = res;
	zassert_equal(res & ZVFS_O_NONBLOCK, 0, "socketpair should block by default");

	res = zsock_fcntl(fixture->sv[0], ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK);
	zassert_not_equal(res, -1,
			  "zsock_fcntl(fixture->sv[0], ZVFS_F_SETFL, flags | ZVFS_O_NONBLOCK) "
			  "failed. errno: %d",
			  errno);

	res = zsock_fcntl(fixture->sv[0], ZVFS_F_GETFL, 0);
	zassert_equal(res ^ flags, ZVFS_O_NONBLOCK, "expected ZVFS_O_NONBLOCK set");
}

ZTEST_USER_F(net_socketpair, test_fcntl_unsupported_cmd)
{
	int res;
	int value = 42;

	/* the request is only filtered when it comes from user mode */
	Z_TEST_SKIP_IFNDEF(CONFIG_USERSPACE);

	/* queue a byte so that a FIONREAD request would report a non-zero count */
	res = zsock_send(fixture->sv[1], "\x42", 1, 0);
	zassert_equal(res, 1, "zsock_send() failed. errno: %d", errno);

	/*
	 * zsock_fcntl() only queries and sets the blocking mode. A request taking a
	 * pointer argument must be rejected rather than handed to the ioctl method.
	 * The pointer only survives the conversion to int on 32-bit targets, but
	 * the request is rejected before the argument is used on any target.
	 */
	errno = 0;
	res = zsock_fcntl(fixture->sv[0], ZFD_IOCTL_FIONREAD, (int)(uintptr_t)&value);
	zassert_equal(res, -1, "zsock_fcntl(ZFD_IOCTL_FIONREAD) should fail");
	zassert_equal(errno, EOPNOTSUPP, "unexpected errno: %d", errno);
	zassert_equal(value, 42, "zsock_fcntl(ZFD_IOCTL_FIONREAD) wrote %d", value);
}
