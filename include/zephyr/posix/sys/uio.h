/*
 * Copyright (c) 2026 Yunjie Ye
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Scatter/gather I/O definitions (<sys/uio.h>)
 *
 * @see <a href="https://pubs.opengroup.org/onlinepubs/9699919799/basedefs/sys_uio.h.html">
 *      POSIX.1-2017 &lt;sys/uio.h&gt;</a>
 */

#ifndef ZEPHYR_INCLUDE_POSIX_SYS_UIO_H_
#define ZEPHYR_INCLUDE_POSIX_SYS_UIO_H_

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * With CONFIG_NET_NAMESPACE_COMPAT_MODE, net_compat.h maps "iovec" to
 * "net_iovec" and the structure is already provided by the network headers.
 */
#if !defined(IOVEC_DEFINED) && !defined(HAVE_IOVEC) && !defined(iovec)
/** @cond INTERNAL_HIDDEN */
#define IOVEC_DEFINED
/** @endcond */
/**
 * @brief A buffer used for scatter/gather I/O.
 */
struct iovec {
	/** Base address of the buffer. */
	void *iov_base;
	/** Length of the buffer in bytes. */
	size_t iov_len;
};
#endif

/**
 * @brief Read data into multiple buffers.
 *
 * @param fd File descriptor to read from.
 * @param iov Array of buffers to fill.
 * @param iovcnt Number of elements in @p iov.
 *
 * @return Number of bytes read, or -1 with @p errno set.
 *
 * @see https://pubs.opengroup.org/onlinepubs/9699919799/functions/readv.html
 */
ssize_t readv(int fd, const struct iovec *iov, int iovcnt);

/**
 * @brief Write data from multiple buffers.
 *
 * @param fd File descriptor to write to.
 * @param iov Array of buffers to write.
 * @param iovcnt Number of elements in @p iov.
 *
 * @return Number of bytes written, or -1 with @p errno set.
 *
 * @see https://pubs.opengroup.org/onlinepubs/9699919799/functions/writev.html
 */
ssize_t writev(int fd, const struct iovec *iov, int iovcnt);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_POSIX_SYS_UIO_H_ */
