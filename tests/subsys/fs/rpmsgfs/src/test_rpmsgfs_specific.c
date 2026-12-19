/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/ztest.h>
#include <zephyr/fs/fs.h>
#include <openamp/open_amp.h>
#include "test_rpmsgfs.h"

ZTEST(rpmsgfs, test_close_remote_gone)
{
	struct rpmsg_endpoint *ept;
	struct fs_file_t file;
	struct fs_dir_t dir;
	uint32_t dest_addr;
	int ret[4];

	zassert_ok(fs_mount(&testfs_mnt));
	fs_file_t_init(&file);
	fs_dir_t_init(&dir);
	zassert_ok(fs_open(&file, "/sml/gone", FS_O_CREATE | FS_O_RDWR));
	zassert_ok(fs_opendir(&dir, "/sml"));

	/* The remote goes away: a name service destroy from the remote clears the address */
	ept = rpmsgfs_test_ept();
	zassert_not_null(ept);
	dest_addr = ept->dest_addr;
	ept->dest_addr = RPMSG_ADDR_ANY;

	ret[0] = fs_close(&file);
	ret[1] = fs_closedir(&dir);
	ret[2] = fs_close(&file);
	ret[3] = fs_closedir(&dir);

	/* The remote keeps this file and directory open while its endpoint exists */
	ept->dest_addr = dest_addr;

	zassert_true(ret[0] < 0);
	zassert_true(ret[1] < 0);
	/* A second close does nothing */
	zassert_ok(ret[2]);
	zassert_ok(ret[3]);

	/* The failed closes released the mount */
	zassert_ok(fs_unmount(&testfs_mnt));
	zassert_ok(fs_mount(&testfs_mnt));
	zassert_ok(fs_unlink("/sml/gone"));
}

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
