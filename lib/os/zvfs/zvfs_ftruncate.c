/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdarg.h>

#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/internal/fdtable_priv.h>
#include <zephyr/internal/syscall_handler.h>

static inline int zvfs_ftruncate_wrap(struct fd_entry *entry, int cmd, ...)
{
	int res;
	va_list args;

	(void)k_mutex_lock(&entry->lock, K_FOREVER);
	va_start(args, cmd);
	res = entry->vtable->ioctl(entry->obj, cmd, args);
	va_end(args);
	k_mutex_unlock(&entry->lock);

	return res;
}

int z_impl_zvfs_ftruncate(int fd, off_t length)
{
	struct fd_entry *entry = zvfs_fd_entry_get(fd);
	struct zvfs_stat st;
	bool lent;
	int res;

	if (entry == NULL) {
		return -1;
	}

	/* a file system's pages lent to mappings come back before it cuts them */
	lent = IS_ENABLED(CONFIG_FILE_SYSTEM_PAGE_LENDING) && (length >= 0) &&
	       (zvfs_ftruncate_wrap(entry, ZFD_IOCTL_STAT, &st) == 0);
	if (lent) {
		z_zvfs_mmap_truncate_begin(st.dev, st.ino, (size_t)length);
	}
	res = zvfs_ftruncate_wrap(entry, ZFD_IOCTL_TRUNCATE, length);
	if (lent) {
		z_zvfs_mmap_truncate_end();
	}
	if (res < 0) {
		return -1;
	}
	if (length >= 0) {
		z_zvfs_mmap_resize(entry->obj, (size_t)length);
	}

	return 0;
}

#ifdef CONFIG_USERSPACE
static int z_vrfy_zvfs_ftruncate(int fd, off_t length)
{
	if (zvfs_fd_syscall_verify(fd) == NULL) {
		return -1;
	}

	return z_impl_zvfs_ftruncate(fd, length);
}

#include <zephyr/syscalls/zvfs_ftruncate_mrsh.c>
#endif /* CONFIG_USERSPACE */
