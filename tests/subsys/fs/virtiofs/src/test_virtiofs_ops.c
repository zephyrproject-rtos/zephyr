/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/ztest.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fs/virtiofs.h>
#include "test_virtiofs.h"

#define PATH(name) VIRTIOFS_MNT "/" name

/* Create a file, write to it, read it back and check the contents survive a
 * close/re-open round trip through the host file system.
 */
ZTEST(virtiofs, test_create_write_read)
{
	static const char payload[] = "virtiofs round trip";
	char buf[sizeof(payload)];
	struct fs_file_t file;

	fs_file_t_init(&file);

	zassert_ok(fs_open(&file, PATH("rw_file"), FS_O_CREATE | FS_O_RDWR),
		   "open for write failed");
	zassert_equal(fs_write(&file, payload, sizeof(payload)), sizeof(payload),
		      "short write");
	zassert_ok(fs_close(&file), "close after write failed");

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, PATH("rw_file"), FS_O_READ), "open for read failed");
	zassert_equal(fs_read(&file, buf, sizeof(buf)), sizeof(buf), "short read");
	zassert_ok(fs_close(&file), "close after read failed");

	zassert_mem_equal(buf, payload, sizeof(payload), "read back mismatch");
}

/* A device that reports max_write == 0 must still be mountable: zero-length
 * writes are no-ops, while non-empty writes are rejected.
 */
ZTEST(virtiofs, test_zero_max_write)
{
	struct virtiofs_fs_data *fs_data = testfs_mnt.fs_data;
	const char byte = 'x';
	struct fs_file_t file;
	uint32_t saved;
	ssize_t zero_ret;
	ssize_t write_ret;

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, PATH("zero_max_write"), FS_O_CREATE | FS_O_RDWR), "open failed");

	saved = fs_data->max_write;
	fs_data->max_write = 0U;

	zero_ret = fs_write(&file, &byte, 0U);
	write_ret = fs_write(&file, &byte, 1U);

	fs_data->max_write = saved;
	zassert_ok(fs_close(&file), "close failed");

	zassert_equal(zero_ret, 0, "zero-length write failed");
	zassert_equal(write_ret, -ENOTSUP, "write with max_write == 0 was not rejected");
}

ZTEST(virtiofs, test_large_permanent_buffers)
{
	/*
	 * Larger than the effective system heap (K_HEAP_MEM_POOL_SIZE) so
	 * bouncing the full payload through the heap fails with -ENOMEM, while
	 * selective bounce allocates only the small FUSE headers.
	 */
	static uint8_t write_buf[3U * 4096U + 37U];
	static uint8_t read_buf[sizeof(write_buf)];
	struct fs_file_t file;

	BUILD_ASSERT(sizeof(write_buf) > K_HEAP_MEM_POOL_SIZE,
		     "payload must exceed effective heap size to prove bounce is skipped");

	for (size_t i = 0; i < sizeof(write_buf); i++) {
		write_buf[i] = (uint8_t)(i + (i >> 8) + (i >> 12));
	}
	memset(read_buf, 0, sizeof(read_buf));
	fs_file_t_init(&file);

	zassert_ok(fs_open(&file, PATH("large_file"), FS_O_CREATE | FS_O_RDWR), "open failed");
	zassert_equal(fs_write(&file, write_buf, sizeof(write_buf)), sizeof(write_buf),
		      "short write");
	zassert_ok(fs_seek(&file, 0, FS_SEEK_SET), "seek failed");
	zassert_equal(fs_read(&file, read_buf, sizeof(read_buf)), sizeof(read_buf), "short read");
	zassert_ok(fs_close(&file), "close failed");
	zassert_mem_equal(read_buf, write_buf, sizeof(write_buf), "read back mismatch");
}

/* stat a freshly written file and confirm type and size. */
ZTEST(virtiofs, test_stat)
{
	static const char payload[] = "0123456789";
	struct fs_file_t file;
	struct fs_dirent stat;

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, PATH("stat_file"), FS_O_CREATE | FS_O_WRITE),
		   "open failed");
	zassert_equal(fs_write(&file, payload, sizeof(payload)), sizeof(payload),
		      "short write");
	zassert_ok(fs_close(&file), "close failed");

	zassert_ok(fs_stat(PATH("stat_file"), &stat), "stat failed");
	zassert_equal(stat.type, FS_DIR_ENTRY_FILE, "not a file");
	zassert_equal(stat.size, sizeof(payload), "unexpected size");
}

/* Create a directory with a couple of files and verify they show up in a
 * readdir, exercising mkdir/opendir/readdir over virtiofs.
 */
ZTEST(virtiofs, test_mkdir_readdir)
{
	struct fs_file_t file;
	struct fs_dir_t dir;
	struct fs_dirent entry;
	bool seen_a = false;
	bool seen_b = false;

	zassert_ok(fs_mkdir(PATH("d")), "mkdir failed");

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, PATH("d/a"), FS_O_CREATE | FS_O_WRITE), "create a failed");
	zassert_ok(fs_close(&file), "close a failed");

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, PATH("d/b"), FS_O_CREATE | FS_O_WRITE), "create b failed");
	zassert_ok(fs_close(&file), "close b failed");

	fs_dir_t_init(&dir);
	zassert_ok(fs_opendir(&dir, PATH("d")), "opendir failed");

	while (true) {
		zassert_ok(fs_readdir(&dir, &entry), "readdir failed");
		if (entry.name[0] == '\0') {
			break;
		}
		if (strcmp(entry.name, "a") == 0) {
			seen_a = true;
		} else if (strcmp(entry.name, "b") == 0) {
			seen_b = true;
		}
	}

	zassert_ok(fs_closedir(&dir), "closedir failed");
	zassert_true(seen_a && seen_b, "created entries not listed");
}

/* Unlink removes a file so a subsequent stat fails. */
ZTEST(virtiofs, test_unlink)
{
	struct fs_file_t file;
	struct fs_dirent stat;

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, PATH("victim"), FS_O_CREATE | FS_O_WRITE), "create failed");
	zassert_ok(fs_close(&file), "close failed");
	zassert_ok(fs_stat(PATH("victim"), &stat), "stat before unlink failed");

	zassert_ok(fs_unlink(PATH("victim")), "unlink failed");
	zassert_not_equal(fs_stat(PATH("victim"), &stat), 0, "file still present after unlink");
}
