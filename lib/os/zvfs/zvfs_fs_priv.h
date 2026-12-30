/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal helpers shared by the ZVFS file system translation units.
 */

#ifndef ZEPHYR_LIB_OS_ZVFS_ZVFS_FS_PRIV_H_
#define ZEPHYR_LIB_OS_ZVFS_ZVFS_FS_PRIV_H_

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct fs_statvfs;
struct zvfs_stat;
struct zvfs_statvfs;
struct zvfs_dirstream;
struct fd_op_vtable;

/** File-descriptor vtable for ZVFS directory streams. */
extern const struct fd_op_vtable fs_dir_fd_op_vtable;

/**
 * @brief Release a directory stream object to the pool.
 *
 * @param d Stream previously returned by zvfs_opendir().
 */
void zvfs_dirstream_free(struct zvfs_dirstream *d);

/**
 * @brief Resolve @p in against the ZVFS current working directory.
 *
 * Lexically normalizes the path: collapses repeated separators, drops "."
 * components, pops on "..", and prefixes the working directory when @p in is
 * relative. The output always begins with '/'.
 *
 * @param in Input path.
 * @param out Destination buffer, which must not alias @p in.
 * @param outsz Size of @p out.
 *
 * @retval 0 on success;
 * @retval -EFAULT when @p in is NULL;
 * @retval -ENOENT when @p in is empty;
 * @retval -ENAMETOOLONG when the result does not fit @p outsz.
 */
int zvfs_resolve_path(const char *in, char *out, size_t outsz);

/**
 * @brief Map Zephyr file system statistics into ZVFS statistics.
 *
 * @param buf Destination.
 * @param vfs Source, from fs_statvfs().
 * @param rdonly True when the containing mount is read-only.
 */
void zvfs_statvfs_from_fs(struct zvfs_statvfs *buf, const struct fs_statvfs *vfs, bool rdonly);
void zvfs_fs_identity(const char *path, struct zvfs_stat *buf);
/* the file at @a path is opened for writing or truncated */
void zvfs_fs_written(const char *path);
void zvfs_statvfs_root(struct zvfs_statvfs *buf);

/* the mode every stat of a file system entry reports: type plus synthesized permissions */
uint32_t zvfs_synth_mode(bool is_dir, bool rdonly);

/** @brief Fill the timestamps of @p buf from the file system entry at @p path, when recorded. */
void zvfs_fs_times(const char *path, struct zvfs_stat *buf);

#ifdef CONFIG_USERSPACE
/**
 * @brief Copy a user-supplied path into a kernel buffer of CONFIG_ZVFS_PATH_MAX bytes.
 *
 * An over-long path is an error to report (-1 with errno ENAMETOOLONG); an
 * invalid pointer is a fault to oops on, per the syscall conventions.
 *
 * @param dst Kernel destination of at least CONFIG_ZVFS_PATH_MAX bytes.
 * @param src User-supplied path.
 *
 * @return 0 on success, -1 with errno set on error.
 */
int zvfs_copy_user_path(char *dst, const char *src);
#endif /* CONFIG_USERSPACE */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_LIB_OS_ZVFS_ZVFS_FS_PRIV_H_ */
