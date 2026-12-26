/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_fat.h"
#include <errno.h>
#include <string.h>

#define FULL_FILE FATFS_MNTP "/full.bin"

/* filling a larger volume would take too long on real media */
#define FULL_MAX_FREE_BYTES (4U * 1024U * 1024U)

/* A write that stores only a part returns the count and sets errno. One that
 * stores nothing fails with -ENOSPC and leaves the file position alone.
 */
void test_fat_full(void)
{
	static struct fs_file_t file;
	/* not a divisor of the cluster size, so that the last write is short */
	static uint8_t buf[500];
	struct fs_statvfs stat;
	size_t total = 0;
	off_t before;
	off_t after;
	ssize_t ret;
	int short_errno;
	int res;

	res = fs_statvfs(FATFS_MNTP, &stat);
	zassert_equal(res, 0, "fs_statvfs failed [%d]", res);

	if (((uint64_t)stat.f_bfree * stat.f_frsize) > FULL_MAX_FREE_BYTES) {
		TC_PRINT("Volume too large, skipping full volume test\n");
		return;
	}

	fs_file_t_init(&file);
	res = fs_open(&file, FULL_FILE, FS_O_CREATE | FS_O_WRITE);
	zassert_equal(res, 0, "fs_open failed [%d]", res);

	memset(buf, 0x5A, sizeof(buf));

	do {
		errno = 0;
		ret = fs_write(&file, buf, sizeof(buf));
		short_errno = errno;
		total += MAX(ret, 0);
	} while (ret == (ssize_t)sizeof(buf));

	if (ret > 0) {
		zassert_equal(short_errno, ENOSPC, "short write set errno to %d", short_errno);
	}

	before = fs_tell(&file);
	ret = fs_write(&file, buf, sizeof(buf));
	after = fs_tell(&file);

	(void)fs_close(&file);
	res = fs_unlink(FULL_FILE);

	zassert_equal(ret, -ENOSPC, "write on a full volume returned %zd", ret);
	zassert_equal(before, (off_t)total, "position %ld after %zu bytes", (long)before, total);
	zassert_equal(after, before, "failed write moved the position");
	zassert_equal(res, 0, "fs_unlink failed [%d]", res);
}
