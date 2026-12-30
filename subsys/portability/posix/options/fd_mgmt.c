/*
 * Copyright (c) 2024, Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/posix/unistd.h>
#include <zephyr/posix/sys/select.h>
#include <zephyr/posix/sys/socket.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/zvfs.h>

int fcntl(int fd, int cmd, ...)
{
	int arg;
	va_list args;

	switch (cmd) {
	case ZVFS_F_DUPFD:
	case ZVFS_F_GETFD:
	case ZVFS_F_SETFD:
	case ZVFS_F_GETFL:
	case ZVFS_F_SETFL:
		break;
	default:
		errno = EINVAL;
		return -1;
	}

	va_start(args, cmd);
	arg = va_arg(args, int);
	va_end(args);

	return zvfs_fcntl(fd, cmd, (uintptr_t)arg);
}
#ifdef CONFIG_POSIX_FD_MGMT_ALIAS_FCNTL
FUNC_ALIAS(fcntl, _fcntl, int);
#endif /* CONFIG_POSIX_FD_MGMT_ALIAS_FCNTL */

int ftruncate(int fd, off_t length)
{
	return zvfs_ftruncate(fd, length);
}
#ifdef CONFIG_POSIX_FD_MGMT_ALIAS_FTRUNCATE
FUNC_ALIAS(ftruncate, _ftruncate, int);
#endif /* CONFIG_POSIX_FD_MGMT_ALIAS_FTRUNCATE */

off_t lseek(int fd, off_t offset, int whence)
{
	return zvfs_lseek(fd, offset, whence);
}
#ifdef CONFIG_POSIX_FD_MGMT_ALIAS_LSEEK
FUNC_ALIAS(lseek, _lseek, off_t);
#endif /* CONFIG_POSIX_FD_MGMT_ALIAS_LSEEK */
