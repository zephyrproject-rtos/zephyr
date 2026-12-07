/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/ztest.h>
#include <zephyr/fs/fs.h>
#include "test_rpmsgfs.h"

ZTEST(rpmsgfs, test_rename_too_long)
{
	/* "/sml/" + 240 is "/test/" + 240 on the remote: each path fits in 255 bytes, but the
	 * request with both paths (511 bytes) does not fit in a 512-byte rpmsg buffer.
	 */
	static char from[5 + 240 + 1] = "/sml/";
	static char to[5 + 240 + 1] = "/sml/";
	struct fs_statvfs sbuf;

	memset(from + 5, 'a', 240);
	memset(to + 5, 'b', 240);

	zassert_ok(fs_mount(&testfs_mnt));
	for (int i = 0; i < 2 * CONFIG_OPENAMP_RSC_TABLE_NUM_RPMSG_BUFF; i++) {
		zassert_equal(fs_rename(from, to), -ENOMEM);
	}

	/* With a leaked TX buffer per rename the pool is empty here, and this request fails
	 * after the wait for a free buffer.
	 */
	zassert_ok(fs_statvfs("/sml", &sbuf));
}

ZTEST(rpmsgfs, test_read_sizes)
{
	static uint8_t wr[1000];
	static uint8_t rd[1200];
	struct fs_dirent entry;
	struct fs_file_t file;

	for (size_t i = 0; i < sizeof(wr); i++) {
		wr[i] = i * 7;
	}

	zassert_ok(fs_mount(&testfs_mnt));
	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, "/sml/sizes", FS_O_CREATE | FS_O_RDWR | FS_O_TRUNC));
	zassert_equal(fs_write(&file, wr, sizeof(wr)), sizeof(wr));

	/* Exact size, answered in several messages */
	zassert_ok(fs_seek(&file, 0, FS_SEEK_SET));
	zassert_equal(fs_read(&file, rd, sizeof(wr)), sizeof(wr));
	zassert_mem_equal(rd, wr, sizeof(wr));

	/* More than the file holds, ends on the empty message */
	zassert_ok(fs_seek(&file, 0, FS_SEEK_SET));
	zassert_equal(fs_read(&file, rd, sizeof(rd)), sizeof(wr));
	zassert_mem_equal(rd, wr, sizeof(wr));

	/* Short read, then end of file, then a read of 0 bytes, which sends no request */
	zassert_ok(fs_seek(&file, 900, FS_SEEK_SET));
	zassert_equal(fs_read(&file, rd, 300), 100);
	zassert_mem_equal(rd, &wr[900], 100);
	zassert_equal(fs_read(&file, rd, 16), 0);
	zassert_equal(fs_read(&file, rd, 0), 0);

	/* fs_stat() returns the name of the entry that was looked up */
	zassert_ok(fs_stat("/sml/sizes", &entry));
	zassert_str_equal(entry.name, "sizes");

	zassert_ok(fs_close(&file));
	zassert_ok(fs_unlink("/sml/sizes"));
}
