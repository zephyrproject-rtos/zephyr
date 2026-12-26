/*
 * Copyright (c) 2026 Yunjie Ye
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <sys/types.h>

#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/util.h>

#include <sys/uio.h>

#if defined(CONFIG_NET_SOCKETS) && !defined(CONFIG_NET_NAMESPACE_COMPAT_MODE)
#include <zephyr/net/socket.h>

/* The network iovec is the POSIX iovec by layout. */
BUILD_ASSERT(sizeof(struct iovec) == sizeof(struct net_iovec),
	     "struct iovec and struct net_iovec must have the same layout");
BUILD_ASSERT(offsetof(struct iovec, iov_base) == offsetof(struct net_iovec, iov_base),
	     "struct iovec and struct net_iovec must have the same layout");
BUILD_ASSERT(offsetof(struct iovec, iov_len) == offsetof(struct net_iovec, iov_len),
	     "struct iovec and struct net_iovec must have the same layout");
#endif

ssize_t readv(int fd, const struct iovec *iov, int iovcnt)
{
	ssize_t total = 0;

	/*
	 * Workaround until the fd table operations include iov methods:
	 * perform one read per element.
	 */
	for (int i = 0; i < iovcnt; i++) {
		ssize_t ret;

		if (iov[i].iov_len == 0) {
			continue;
		}

		ret = zvfs_read(fd, iov[i].iov_base, iov[i].iov_len, NULL);
		if (ret < 0) {
			return total > 0 ? total : -1;
		}

		total += ret;
		if ((size_t)ret < iov[i].iov_len) {
			break;
		}
	}

	return total;
}

ssize_t writev(int fd, const struct iovec *iov, int iovcnt)
{
	ssize_t total = 0;

	/*
	 * Workaround until the fd table operations include iov methods:
	 * perform one write per element.
	 */
	for (int i = 0; i < iovcnt; i++) {
		ssize_t ret;

		if (iov[i].iov_len == 0) {
			continue;
		}

		ret = zvfs_write(fd, iov[i].iov_base, iov[i].iov_len, NULL);
		if (ret < 0) {
			return total > 0 ? total : -1;
		}

		total += ret;
		if ((size_t)ret < iov[i].iov_len) {
			break;
		}
	}

	return total;
}
