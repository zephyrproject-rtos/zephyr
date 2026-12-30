/*
 * Copyright (c) 2023 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/init.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fs/fs_sys.h>
#include <zephyr/fs/ext2.h>
#include <zephyr/logging/log.h>

#include "../fs_impl.h"
#include "ext2.h"
#include "ext2_diskops.h"
#include "ext2_impl.h"
#include "ext2_struct.h"

LOG_MODULE_DECLARE(ext2);

K_MEM_SLAB_DEFINE_TYPE(file_struct_slab, struct ext2_file, CONFIG_EXT2_MAX_FILES);

/* Root, "." and ".." are not valid unlink/rename targets. A root lookup
 * also leaves parent NULL, which the backend must not dereference.
 */
static bool ext2_forbidden_path(const char *path)
{
	const char *name;

	if (path == NULL) {
		return true;
	}

	while (*path == '/') {
		path++;
	}

	if (*path == '\0') {
		return true;
	}

	name = path;
	while (*path != '\0') {
		if (*path == '/') {
			name = path + 1;
		}
		path++;
	}

	if (name[0] == '\0') {
		return true;
	}

	if (name[0] == '.' && name[1] == '\0') {
		return true;
	}

	if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
		return true;
	}

	return false;
}

/* File operations */

static int ext2_open(struct fs_file_t *filp, const char *fs_path, fs_mode_t flags)
{
	int rc, ret = 0;
	struct ext2_file *file;
	struct ext2_data *fs = filp->mp->fs_data;

	if (fs->open_files >= CONFIG_EXT2_MAX_FILES) {
		LOG_DBG("Too many open files");
		return -EMFILE;
	}

	LOG_DBG("Open mode: Rd:%d Wr:%d App:%d Creat:%d",
			(flags & FS_O_READ) != 0,
			(flags & FS_O_WRITE) != 0,
			(flags & FS_O_APPEND) != 0,
			(flags & FS_O_CREATE) != 0);

	const char *path = fs_impl_strip_prefix(fs_path, filp->mp);
	struct ext2_lookup_args args = {
		.path = path,
		.inode = NULL,
		.flags = LOOKUP_ARG_OPEN,
	};

	if (flags & FS_O_CREATE) {
		args.flags |= LOOKUP_ARG_CREATE;
		args.parent = NULL;
	}

	rc = ext2_lookup_inode(fs, &args);
	if (rc < 0) {
		return rc;
	}

	/* Inodes allocated by lookup. Must be freed in manually. */
	struct ext2_inode *found_inode = args.inode;

	/* Not NULL if FS_O_CREATE and found_inode == NULL */
	struct ext2_inode *parent = args.parent;

	/* File has to be created */
	if (flags & FS_O_CREATE && found_inode == NULL) {
		LOG_DBG("Returned from lookup & create: '%s':%d creating file: %d",
				path + args.name_pos, args.name_len, found_inode == NULL);

		struct ext2_inode *new_inode;

		rc = ext2_inode_get(fs, 0, &new_inode);
		if (rc < 0) {
			ret = rc;
			goto out;
		}

		rc = ext2_create_file(parent, new_inode, &args);
		if (rc < 0) {
			ext2_inode_drop(new_inode);
			ret = rc;
			goto out;
		}

		found_inode = new_inode;
	}

	if ((found_inode->i_mode & EXT2_S_IFMT) != EXT2_S_IFREG) {
		ret = -EINVAL;
		goto out;
	}

	rc = k_mem_slab_alloc(&file_struct_slab, (void **)&file, K_FOREVER);
	if (rc < 0) {
		ret = -ENOMEM;
		goto out;
	}

	file->f_inode = found_inode;
	file->f_off = 0;
	file->f_flags = flags & (FS_O_RDWR | FS_O_APPEND);

	filp->filep = file;

	ext2_inode_drop(parent);
	return 0;

out:
	ext2_inode_drop(found_inode);
	ext2_inode_drop(parent);
	return ret;
}

static int ext2_close(struct fs_file_t *filp)
{
	struct ext2_file *f = filp->filep;
	int sync_rc;
	int drop_rc;

	if (f == NULL) {
		return 0;
	}

	sync_rc = ext2_inode_sync(f->f_inode);
	drop_rc = ext2_inode_drop(f->f_inode);

	k_mem_slab_free(&file_struct_slab, (void *)f);
	filp->filep = NULL;

	/* Closing is terminal; a second fs_close() only clears the core handle. */
	return sync_rc < 0 ? sync_rc : drop_rc;
}

static ssize_t ext2_read(struct fs_file_t *filp, void *dest, size_t nbytes)
{
	struct ext2_file *f = filp->filep;

	if ((f->f_flags & FS_O_READ) == 0) {
		return -EACCES;
	}

	ssize_t r = ext2_inode_read(f->f_inode, dest, f->f_off, nbytes);

	if (r < 0) {
		return r;
	}
	f->f_off += r;
	return r;
}

static ssize_t ext2_write(struct fs_file_t *filp, const void *src, size_t nbytes)
{
	struct ext2_file *f = filp->filep;

	if ((f->f_flags & FS_O_WRITE) == 0) {
		return -EACCES;
	}

	if (f->f_flags & FS_O_APPEND) {
		f->f_off = f->f_inode->i_size;
	}

	ssize_t r = ext2_inode_write(f->f_inode, src, f->f_off, nbytes);

	if (r < 0) {
		return r;
	}

	f->f_off += r;
	return r;
}

static int ext2_lseek(struct fs_file_t *filp, off_t off, int whence)
{
	struct ext2_file *f = filp->filep;
	off_t new_off = 0;

	switch (whence) {
	case FS_SEEK_SET:
		new_off = off;
		break;

	case FS_SEEK_CUR:
		new_off = f->f_off + off;
		break;

	case FS_SEEK_END:
		new_off = f->f_inode->i_size + off;
		break;

	default:
		return -EINVAL;
	}

	/* New offset not inside the file. */
	if (new_off < 0 || new_off > f->f_inode->i_size) {
		return -EINVAL;
	}
	f->f_off = new_off;
	return 0;
}

static off_t ext2_tell(struct fs_file_t *filp)
{
	struct ext2_file *f = filp->filep;

	return f->f_off;
}

static int ext2_truncate(struct fs_file_t *filp, off_t length)
{
	struct ext2_file *f = filp->filep;

	if ((f->f_flags & FS_O_WRITE) == 0) {
		return -EACCES;
	}

	int rc = ext2_inode_trunc(f->f_inode, length);

	if (rc < 0) {
		return rc;
	}
	return 0;
}

static int ext2_sync(struct fs_file_t *filp)
{
	struct ext2_file *f = filp->filep;

	int rc = ext2_inode_sync(f->f_inode);

	if (rc >= 0) {
		return 0;
	}
	return rc;
}

/* Directory operations */

static int ext2_mkdir(struct fs_mount_t *mountp, const char *name)
{
	int rc, ret = 0;
	struct ext2_data *fs = mountp->fs_data;

	const char *path = fs_impl_strip_prefix(name, mountp);
	struct ext2_lookup_args args = {
		.path = path,
		.inode = NULL,
		.parent = NULL,
	};

	args.flags = LOOKUP_ARG_CREATE;

	rc = ext2_lookup_inode(fs, &args);
	if (rc < 0) {
		return rc;
	}

	struct ext2_inode *found_inode = args.inode;
	struct ext2_inode *parent = args.parent;

	LOG_DBG("Returned from lookup & create: '%s':%d res: %d",
			path + args.name_pos, args.name_len, found_inode == NULL);

	if (found_inode != NULL) {
		ret = -EEXIST;
		goto out;
	}

	rc = ext2_inode_get(fs, 0, &found_inode);
	if (rc < 0) {
		ret = rc;
		goto out;
	}

	rc = ext2_create_dir(parent, found_inode, &args);
	if (rc < 0) {
		ret = rc;
	}

out:
	ext2_inode_drop(parent);
	ext2_inode_drop(found_inode);
	return ret;
}

static int ext2_opendir(struct fs_dir_t *dirp, const char *fs_path)
{
	int rc, ret = 0;
	struct ext2_file *dir;
	const char *path = fs_impl_strip_prefix(fs_path, dirp->mp);
	struct ext2_data *fs = dirp->mp->fs_data;
	struct ext2_lookup_args args = {
		.path = path,
		.inode = NULL,
		.flags = LOOKUP_ARG_OPEN,
	};

	rc = ext2_lookup_inode(fs, &args);
	if (rc < 0) {
		return rc;
	}

	struct ext2_inode *found_inode = args.inode;

	if (!(found_inode->i_mode & EXT2_S_IFDIR)) {
		ret = -ENOTDIR;
		goto out;
	}

	rc = k_mem_slab_alloc(&file_struct_slab, (void **)&dir, K_FOREVER);
	if (rc < 0) {
		ret = -ENOMEM;
		goto out;
	}

	if (!dir) {
		ret = -ENOMEM;
		goto out;
	}

	dir->f_inode = found_inode;
	dir->f_off = 0;

	dirp->dirp = dir;
	return 0;

out:
	ext2_inode_drop(found_inode);
	return ret;
}

static int ext2_readdir(struct fs_dir_t *dirp, struct fs_dirent *entry)
{
	struct ext2_file *dir = dirp->dirp;
	int rc = ext2_get_direntry(dir, entry);

	if (rc < 0) {
		return rc;
	}

	return 0;
}

static int ext2_closedir(struct fs_dir_t *dirp)
{
	struct ext2_file *dir = dirp->dirp;

	ext2_inode_drop(dir->f_inode);
	k_mem_slab_free(&file_struct_slab, (void *)dir);
	return 0;
}

/* File system level operations */

#ifdef CONFIG_FILE_SYSTEM_MKFS
FS_EXT2_DECLARE_DEFAULT_CONFIG(ext2_default_cfg);
#endif

/* Superblock is used only once. Because ext2 may have only one instance at the time we could
 * statically allocate this strusture.
 * Alignment needed for reads to work with DMAs that force it (e.g. stm32 SDMMC + DMA).
 */
static struct ext2_disk_superblock __aligned(CONFIG_EXT2_SUPERBLOCK_ALIGNMENT) superblock;

static int ext2_mount(struct fs_mount_t *mountp)
{
	int ret = 0;
	struct ext2_data *fs = NULL;
#ifdef CONFIG_FILE_SYSTEM_MKFS
	bool do_format = false;
	bool possible_format = (mountp->flags & FS_MOUNT_FLAG_NO_FORMAT) == 0 &&
				(mountp->flags & FS_MOUNT_FLAG_READ_ONLY) == 0;
#endif

	ret = ext2_init_storage(&fs, mountp->storage_dev, mountp->flags);
	if (ret < 0) {
		goto err;
	}

	fs->flags = 0;
	if (mountp->flags & FS_MOUNT_FLAG_READ_ONLY) {
		fs->flags |= EXT2_DATA_FLAGS_RO;
	}

	ret = fs->backend_ops->read_superblock(fs, &superblock);
	if (ret < 0) {
		goto err;
	}

	ret = ext2_verify_disk_superblock(&superblock);
	if (ret == 0) {
		fs->block_size = 1024 << superblock.s_log_block_size;

	} else if (ret == -EROFS) {
		fs->block_size = 1024 << superblock.s_log_block_size;
		fs->flags |= EXT2_DATA_FLAGS_RO;

#ifdef CONFIG_FILE_SYSTEM_MKFS
	} else if (ret == -EINVAL && possible_format) {
		do_format = true;
		fs->block_size = ext2_default_cfg.block_size;
#endif

	} else {
		goto err;
	}

	if (fs->block_size % fs->write_size != 0) {
		LOG_ERR("Blocks size isn't multiple of sector size. (bsz: %d, ssz: %d)",
				fs->block_size, fs->write_size);
		ret = -ENOTSUP;
		goto err;
	}

	ext2_init_blocks_slab(fs);

#ifdef CONFIG_FILE_SYSTEM_MKFS
	if (do_format) {
		LOG_INF("Formatting the storage device");

		ret = ext2_format(fs, &ext2_default_cfg);
		if (ret < 0) {
			goto err;
		}
		/* We don't need to verify superblock here again. Format has succeeded hence
		 * superblock must be valid.
		 */
	}
#endif

	ret = ext2_init_fs(fs);
	if (ret < 0) {
		goto err;
	}

	mountp->fs_data = fs;
	return 0;

err:
	ext2_close_struct(fs);
	return ret;
}

#if defined(CONFIG_FILE_SYSTEM_MKFS)

static int ext2_mkfs(uintptr_t dev_id, void *vcfg, int flags)
{
	int ret = 0;
	struct ext2_data *fs;
	struct ext2_cfg *cfg = vcfg;

	if (cfg == NULL) {
		cfg = &ext2_default_cfg;
	}

	ret = ext2_init_storage(&fs, (const void *)dev_id, flags);
	if (ret < 0) {
		LOG_ERR("Initialization of %ld device failed (%d)", dev_id, ret);
		goto out;
	}

	fs->block_size = cfg->block_size;

	ext2_init_blocks_slab(fs);

	LOG_INF("Formatting the storage device");
	ret = ext2_format(fs, cfg);
	if (ret < 0) {
		LOG_ERR("Format of %ld device failed (%d)", dev_id, ret);
	}

out:
	ext2_close_struct(fs);
	return ret;
}

#endif /* CONFIG_FILE_SYSTEM_MKFS */

static int ext2_unmount(struct fs_mount_t *mountp)
{
	int ret;
	struct ext2_data *fs = mountp->fs_data;

	ret = ext2_close_fs(fs);
	if (ret < 0) {
		return ret;
	}

	ret = ext2_close_struct(fs);
	if (ret < 0) {
		return ret;
	}
	mountp->fs_data = NULL;
	return 0;
}

static int ext2_unlink(struct fs_mount_t *mountp, const char *name)
{
	int rc, ret = 0;
	struct ext2_data *fs = mountp->fs_data;

	const char *path = fs_impl_strip_prefix(name, mountp);
	struct ext2_lookup_args args = {
		.path = path,
		.inode = NULL,
		.parent = NULL,
	};

	if (ext2_forbidden_path(path)) {
		return -EINVAL;
	}

	args.flags = LOOKUP_ARG_UNLINK;

	rc = ext2_lookup_inode(fs, &args);
	if (rc < 0) {
		return rc;
	}

	ret = ext2_inode_unlink(args.parent, args.inode, args.offset);

	rc = ext2_inode_drop(args.parent);
	if (rc < 0) {
		LOG_WRN("Parent inode not dropped correctly in unlink (%d)", rc);
	}
	rc = ext2_inode_drop(args.inode);
	if (rc < 0) {
		LOG_WRN("Unlinked inode not dropped correctly in unlink (%d)", rc);
	}
	return ret;
}

static int ext2_rename(struct fs_mount_t *mountp, const char *from, const char *to)
{
	int rc, ret = 0;
	struct ext2_data *fs = mountp->fs_data;

	LOG_DBG("Rename: %s -> %s", from, to);

	const char *path_from = fs_impl_strip_prefix(from, mountp);
	const char *path_to = fs_impl_strip_prefix(to, mountp);

	if (ext2_forbidden_path(path_from) || ext2_forbidden_path(path_to)) {
		return -EINVAL;
	}

	struct ext2_lookup_args args_from = {
		.path = path_from,
		.inode = NULL,
		.parent = NULL,
		.flags = LOOKUP_ARG_UNLINK,
	};

	struct ext2_lookup_args args_to = {
		.path = path_to,
		.inode = NULL,
		.parent = NULL,
		.flags = LOOKUP_ARG_CREATE,
	};

	rc = ext2_lookup_inode(fs, &args_from);
	if (rc < 0) {
		return rc;
	}

	rc = ext2_lookup_inode(fs, &args_to);
	if (rc < 0) {
		return rc;
	}

	if (args_to.inode != NULL) {
		/* Replace existing directory entry with new one. */
		ret = ext2_replace_file(&args_from, &args_to);
	} else {
		/* Moving to new location */
		ret = ext2_move_file(&args_from, &args_to);
	}

	ext2_inode_drop(args_from.inode);
	ext2_inode_drop(args_from.parent);
	ext2_inode_drop(args_to.inode);
	ext2_inode_drop(args_to.parent);
	return ret;
}

static int ext2_stat(struct fs_mount_t *mountp, const char *path, struct fs_dirent *entry)
{
	int rc;
	struct ext2_data *fs = mountp->fs_data;

	path = fs_impl_strip_prefix(path, mountp);

	struct ext2_lookup_args args = {
		.path = path,
		.parent = NULL,
		.flags = LOOKUP_ARG_STAT,
	};

	rc = ext2_lookup_inode(fs, &args);
	if (rc < 0) {
		return rc;
	}

	uint32_t offset = args.offset;
	struct ext2_file dir = {.f_inode = args.parent ? args.parent : args.inode, .f_off = offset};

	rc = ext2_get_direntry(&dir, entry);

	ext2_inode_drop(args.parent);
	ext2_inode_drop(args.inode);
	return rc;
}

static int ext2_statvfs(struct fs_mount_t *mountp, const char *path, struct fs_statvfs *stat)
{
	ARG_UNUSED(path);
	struct ext2_data *fs = mountp->fs_data;

	stat->f_bsize = fs->block_size;
	stat->f_frsize = fs->block_size;
	stat->f_blocks = fs->sblock.s_blocks_count;
	stat->f_bfree = fs->sblock.s_free_blocks_count;

	return 0;
}

static int ext2_utime(struct fs_mount_t *mountp, const char *path, const struct timespec times[2])
{
	int rc;
	struct ext2_data *fs = mountp->fs_data;

	path = fs_impl_strip_prefix(path, mountp);

	struct ext2_lookup_args args = {
		.path = path,
		.inode = NULL,
		.flags = LOOKUP_ARG_OPEN,
	};

	rc = ext2_lookup_inode(fs, &args);
	if (rc < 0) {
		return rc;
	}

	if (times[0].tv_nsec != FS_UTIME_OMIT) {
		args.inode->i_atime = (uint32_t)times[0].tv_sec;
	}
	if (times[1].tv_nsec != FS_UTIME_OMIT) {
		args.inode->i_mtime = (uint32_t)times[1].tv_sec;
	}
	args.inode->i_ctime = ext2_now();

	rc = ext2_commit_inode(args.inode);

	ext2_inode_drop(args.inode);
	return rc;
}

/* File system interface */

/*
 * The driver was written assuming external serialization - the lookup and
 * block-fetch state is shared - which concurrently running processes do not
 * provide; one lock serializes every operation (ext2 supports one mounted
 * instance at a time, see the superblock note above).
 */
static K_MUTEX_DEFINE(ext2_op_lock);

static int ext2_locked_open(struct fs_file_t *filp, const char *fs_path, fs_mode_t flags)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_open(filp, fs_path, flags);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_close(struct fs_file_t *filp)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_close(filp);
	k_mutex_unlock(&ext2_op_lock);

	return ret;

}

static ssize_t ext2_locked_read(struct fs_file_t *filp, void *dest, size_t nbytes)
{
	ssize_t ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_read(filp, dest, nbytes);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static ssize_t ext2_locked_write(struct fs_file_t *filp, const void *src, size_t nbytes)
{
	ssize_t ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_write(filp, src, nbytes);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_lseek(struct fs_file_t *filp, off_t off, int whence)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_lseek(filp, off, whence);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static off_t ext2_locked_tell(struct fs_file_t *filp)
{
	off_t ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_tell(filp);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_truncate(struct fs_file_t *filp, off_t length)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_truncate(filp, length);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_sync(struct fs_file_t *filp)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_sync(filp);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_mkdir(struct fs_mount_t *mountp, const char *name)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_mkdir(mountp, name);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_opendir(struct fs_dir_t *dirp, const char *fs_path)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_opendir(dirp, fs_path);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_readdir(struct fs_dir_t *dirp, struct fs_dirent *entry)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_readdir(dirp, entry);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_closedir(struct fs_dir_t *dirp)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_closedir(dirp);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_mount(struct fs_mount_t *mountp)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_mount(mountp);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_unmount(struct fs_mount_t *mountp)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_unmount(mountp);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_unlink(struct fs_mount_t *mountp, const char *name)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_unlink(mountp, name);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_rename(struct fs_mount_t *mountp, const char *from, const char *to)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_rename(mountp, from, to);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_stat(struct fs_mount_t *mountp, const char *path, struct fs_dirent *entry)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_stat(mountp, path, entry);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_statvfs(struct fs_mount_t *mountp, const char *path, struct fs_statvfs *stat)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_statvfs(mountp, path, stat);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

static int ext2_locked_utime(struct fs_mount_t *mountp, const char *path,
			     const struct timespec times[2])
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_utime(mountp, path, times);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}

#if defined(CONFIG_FILE_SYSTEM_MKFS)
static int ext2_locked_mkfs(uintptr_t dev_id, void *vcfg, int flags)
{
	int ret;

	(void)k_mutex_lock(&ext2_op_lock, K_FOREVER);
	ret = ext2_mkfs(dev_id, vcfg, flags);
	k_mutex_unlock(&ext2_op_lock);

	return ret;
}
#endif /* CONFIG_FILE_SYSTEM_MKFS */

static const struct fs_file_system_t ext2_fs = {
	.open = ext2_locked_open,
	.close = ext2_locked_close,
	.read = ext2_locked_read,
	.write = ext2_locked_write,
	.lseek = ext2_locked_lseek,
	.tell = ext2_locked_tell,
	.truncate = ext2_locked_truncate,
	.sync = ext2_locked_sync,
	.mkdir = ext2_locked_mkdir,
	.opendir = ext2_locked_opendir,
	.readdir = ext2_locked_readdir,
	.closedir = ext2_locked_closedir,
	.mount = ext2_locked_mount,
	.unmount = ext2_locked_unmount,
	.unlink = ext2_locked_unlink,
	.rename = ext2_locked_rename,
	.stat = ext2_locked_stat,
	.utime = ext2_locked_utime,
	.statvfs = ext2_locked_statvfs,
#if defined(CONFIG_FILE_SYSTEM_MKFS)
	.mkfs = ext2_locked_mkfs,
#endif
};

#define DT_DRV_COMPAT zephyr_fstab_ext2

#define DEFINE_FS(inst)                                                                            \
	BUILD_ASSERT(DT_INST_PROP(inst, disk_access), "EXT2 needs disk-access");                   \
	struct fs_mount_t FS_FSTAB_ENTRY(DT_DRV_INST(inst)) = {                                    \
		.type = FS_EXT2,                                                                   \
		.mnt_point = DT_INST_PROP(inst, mount_point),                                      \
		.storage_dev = DT_INST_PROP(inst, disk_name),                                      \
		.flags = FSTAB_ENTRY_DT_MOUNT_FLAGS(DT_DRV_INST(inst)),                            \
	};

DT_INST_FOREACH_STATUS_OKAY(DEFINE_FS);

#ifdef CONFIG_EXT2_FSTAB_AUTOMOUNT
#define REFERENCE_MOUNT(inst)                                                                      \
	IF_ENABLED(DT_INST_PROP(inst, automount), ((&FS_FSTAB_ENTRY(DT_DRV_INST(inst))),))

static void automount_if_enabled(struct fs_mount_t *mountp)
{
	int ret;

	/* We already filter it during build. */
	__ASSERT_NO_MSG((mountp->flags & FS_MOUNT_FLAG_AUTOMOUNT) != 0);

	ret = fs_mount(mountp);
	if (ret < 0) {
		LOG_ERR("Error mounting filesystem: at %s: %d", mountp->mnt_point, ret);
	} else {
		LOG_DBG("EXT2 Filesystem \"%s\" initialized", mountp->mnt_point);
	}
}
#endif /* CONFIG_EXT2_FSTAB_AUTOMOUNT */

static int ext2_init(void)
{
	int rc = fs_register(FS_EXT2, &ext2_fs);

	if (rc < 0) {
		LOG_WRN("Ext2 register error (%d)\n", rc);
	} else {
		LOG_DBG("Ext2 fs registered\n");
	}
#ifdef CONFIG_EXT2_FSTAB_AUTOMOUNT
	if (rc == 0) {
		struct fs_mount_t *partitions[] = {DT_INST_FOREACH_STATUS_OKAY(REFERENCE_MOUNT)};

		for (size_t i = 0; i < ARRAY_SIZE(partitions); i++) {
			struct fs_mount_t *mpi = partitions[i];

			automount_if_enabled(mpi);
		}
	}
#endif /* CONFIG_EXT2_FSTAB_AUTOMOUNT */

	return rc;
}

SYS_INIT(ext2_init, POST_KERNEL, CONFIG_FILE_SYSTEM_INIT_PRIORITY);
