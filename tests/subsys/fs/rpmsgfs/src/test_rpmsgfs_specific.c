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
