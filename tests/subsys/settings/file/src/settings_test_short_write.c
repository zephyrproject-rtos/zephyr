/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <settings_test.h>
#include <settings/settings_file.h>
#include <zephyr/fs/fs_sys.h>

#define FULL_FS_TYPE FS_TYPE_EXTERNAL_BASE
#define FULL_FS_MNTP "/full"

/* A file system with one empty file and room for space_left bytes. Like FAT, it
 * stores what fits and returns a short count.
 */
static size_t space_left;
static size_t stored;

static int full_open(struct fs_file_t *filp, const char *fs_path, fs_mode_t flags)
{
	return 0;
}

static ssize_t full_read(struct fs_file_t *filp, void *dest, size_t nbytes)
{
	return 0;
}

static ssize_t full_write(struct fs_file_t *filp, const void *src, size_t nbytes)
{
	size_t len = MIN(nbytes, space_left);

	space_left -= len;
	stored += len;

	return len;
}

static int full_lseek(struct fs_file_t *filp, off_t off, int whence)
{
	return 0;
}

static off_t full_tell(struct fs_file_t *filp)
{
	return stored;
}

static int full_truncate(struct fs_file_t *filp, off_t length)
{
	space_left += stored - length;
	stored = length;

	return 0;
}

static int full_close(struct fs_file_t *filp)
{
	return 0;
}

static int full_mount(struct fs_mount_t *mountp)
{
	return 0;
}

static int full_unmount(struct fs_mount_t *mountp)
{
	return 0;
}

static const struct fs_file_system_t full_fs = {
	.open = full_open,
	.read = full_read,
	.write = full_write,
	.lseek = full_lseek,
	.tell = full_tell,
	.truncate = full_truncate,
	.close = full_close,
	.mount = full_mount,
	.unmount = full_unmount,
};

static struct fs_mount_t full_mnt = {
	.type = FULL_FS_TYPE,
	.mnt_point = FULL_FS_MNTP,
};

ZTEST(settings_config_fs, test_config_save_short_write)
{
	static struct settings_file cf = {
		.cf_name = FULL_FS_MNTP "/set",
		.cf_maxlines = 1000,
	};
	uint8_t val[8] = {0};
	size_t needed;
	int rc;

	rc = fs_register(FULL_FS_TYPE, &full_fs);
	zassert_equal(rc, 0, "can't register file system [%d]", rc);
	rc = fs_mount(&full_mnt);
	zassert_equal(rc, 0, "can't mount file system [%d]", rc);

	config_wipe_srcs();
	rc = settings_file_dst(&cf);
	zassert_equal(rc, 0, "can't register FS as configuration destination");

	space_left = SIZE_MAX;
	stored = 0;
	rc = settings_save_one("myfoo/mybar", val, sizeof(val));
	zassert_equal(rc, 0, "save with enough space failed [%d]", rc);
	needed = stored;
	zassert_true(needed > sizeof(val), "only %zu bytes stored", needed);

	/* No matter where the volume gets full, the save must fail. It must not
	 * leave a part of the line behind, that would hide the lines after it.
	 */
	for (size_t space = 0; space < needed; space++) {
		space_left = space;
		rc = settings_save_one("myfoo/mybar", val, sizeof(val));
		zassert_not_equal(rc, 0, "save with %zu of %zu bytes stored passed", space, needed);
		zassert_equal(stored, needed, "file has %zu instead of %zu bytes", stored, needed);
	}

	config_wipe_srcs();
	rc = fs_unmount(&full_mnt);
	zassert_equal(rc, 0, "can't unmount file system [%d]", rc);
	rc = fs_unregister(FULL_FS_TYPE, &full_fs);
	zassert_equal(rc, 0, "can't unregister file system [%d]", rc);
}
