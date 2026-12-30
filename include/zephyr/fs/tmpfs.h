/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief tmpfs mount options
 */

#ifndef ZEPHYR_INCLUDE_FS_TMPFS_H_
#define ZEPHYR_INCLUDE_FS_TMPFS_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief A tmpfs mount's options and record.
 *
 * Given as the @c fs_data of a @c fs_mount_t of type @c FS_TMPFS; a mount without one
 * takes the defaults. The object belongs to the mount while it is mounted.
 */
struct fs_tmpfs {
	/**
	 * Bytes the mount may hold, its nodes included; 0 for
	 * @kconfig{CONFIG_TMPFS_DEFAULT_SIZE_PERCENT} percent of the memory its pages come
	 * from.
	 */
	size_t size;
	/** The mount's record, set by tmpfs. */
	void *data;
};

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_FS_TMPFS_H_ */
