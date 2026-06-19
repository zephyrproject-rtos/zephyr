/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVFS file descriptor table internals
 */

#ifndef ZEPHYR_INCLUDE_SYS_INTERNAL_FDTABLE_PRIV_H_
#define ZEPHYR_INCLUDE_SYS_INTERNAL_FDTABLE_PRIV_H_

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#ifdef __cplusplus
extern "C" {
#endif

struct fd_op_vtable;

struct fd_entry {
	/** I/O object behind the description */
	void *obj;
	/** Operations of the I/O object */
	const struct fd_op_vtable *vtable;
	/** Number of descriptors that refer to the description; 0 when it is free */
	atomic_t refcount;
	/** Serializes operations on the description */
	struct k_mutex lock;
	/** Condition variable for waiters on the description, used with @c lock */
	struct k_condvar cond;
	/** File offset, shared by every descriptor of the description */
	size_t offset;
	/** Object type, as ZVFS_MODE_* bits */
	uint32_t mode;
};


/**
 * @brief Get the open file description of a descriptor.
 *
 * @param fd File descriptor.
 *
 * @return The description, or NULL with errno set to EBADF when @p fd is out of range or not
 *         open.
 */
struct fd_entry *zvfs_fd_entry_get(int fd);

/**
 * @brief Get the open file description of a descriptor for a system call handler.
 *
 * As zvfs_fd_entry_get(). In a system call made from user mode, the calling thread must also
 * have access to the description; otherwise the kernel oopses.
 *
 * @param fd File descriptor.
 *
 * @return The description, or NULL with errno set to EBADF when @p fd is out of range or not
 *         open.
 */
struct fd_entry *zvfs_fd_syscall_verify(int fd);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SYS_INTERNAL_FDTABLE_PRIV_H_ */
