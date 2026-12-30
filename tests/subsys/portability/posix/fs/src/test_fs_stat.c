/*
 * Copyright (c) 2023 Nikhef
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <string.h>
#include <zephyr/posix/fcntl.h>
#include <zephyr/posix/unistd.h>
#include <zephyr/posix/dirent.h>
#include "test_fs.h"

#define FILL_SIZE 128

#define TEST_FILE_SIZE     80
#define TEST_DIR_FILE_SIZE 1000

#define TEST_EMPTY_FILE FATFS_MNTP "/empty.dat"

static void create_file(const char *filename, uint32_t size)
{
	int fh;

	fh = open(filename, O_CREAT | O_WRONLY, 0440);
	zassert(fh >= 0, "Failed creating test file");

	uint8_t filling[FILL_SIZE];

	while (size > FILL_SIZE) {
		zassert_equal(FILL_SIZE, write(fh, filling, FILL_SIZE));
		size -= FILL_SIZE;
	}

	zassert_equal(size, write(fh, filling, size));

	zassert_ok(close(fh));
}

static void before_fn(void *unused)
{
	ARG_UNUSED(unused);

	zassert_ok(mkdir(TEST_DIR, 0070));

	create_file(TEST_FILE, TEST_FILE_SIZE);
	create_file(TEST_DIR_FILE, TEST_DIR_FILE_SIZE);
	create_file(TEST_EMPTY_FILE, 0);
}

static void after_fn(void *unused)
{
	ARG_UNUSED(unused);

	zassert_ok(unlink(TEST_FILE));
	zassert_ok(unlink(TEST_DIR_FILE));
	zassert_ok(rmdir(TEST_DIR));
}

ZTEST_SUITE(posix_fs_stat_test, NULL, test_mount, before_fn, after_fn, test_unmount);

/**
 * @brief Test stat command on file
 *
 * @details Tests file in root, file in directory, non-existing file and empty file.
 */
ZTEST(posix_fs_stat_test, test_fs_stat_file)
{
	struct stat buf;

	zassert_equal(0, stat(TEST_FILE, &buf));
	zassert_equal(TEST_FILE_SIZE, buf.st_size);
	zassert_equal(S_IFREG, buf.st_mode & S_IFMT);
	/* The block-size hint (from statvfs) must still be populated. */
	zassert_true(buf.st_blksize > 0);
	zassert_equal(buf.st_blocks, (buf.st_size + buf.st_blksize - 1) / buf.st_blksize);

	zassert_equal(0, stat(TEST_DIR_FILE, &buf));
	zassert_equal(TEST_DIR_FILE_SIZE, buf.st_size);
	zassert_equal(S_IFREG, buf.st_mode & S_IFMT);

	zassert_not_equal(0, stat(TEST_ROOT "foo.txt", &buf));
	zassert_not_equal(0, stat("", &buf));

	zassert_equal(0, stat(TEST_EMPTY_FILE, &buf));

	zassert_equal(0, buf.st_size);
	zassert_equal(S_IFREG, buf.st_mode & S_IFMT);
}

/**
 * @brief Test stat command on dir
 *
 * @details Tests if we can retrieve stastics for a directory. This should only provide S_IFDIR
 *          return value.
 */
ZTEST(posix_fs_stat_test, test_fs_stat_dir)
{
	struct stat buf;

	zassert_equal(0, stat(TEST_DIR, &buf));

	zassert_equal(0, buf.st_size);
	zassert_equal(S_IFDIR, buf.st_mode & S_IFMT);

	zassert_equal(0, stat(TEST_ROOT, &buf));
}

/**
 * @brief Test fstat command on file
 *
 * @details Tests file in root, file in directory, and empty file
 */
ZTEST(posix_fs_stat_test, test_fs_fstat_file)
{
	struct stat buf;

	int test_file_fd = open(TEST_FILE, O_RDONLY);
	int dir_file_fd = open(TEST_DIR_FILE, O_RDONLY);
	int empty_file_fd = open(TEST_EMPTY_FILE, O_RDONLY);

	zassert_not_equal(-1, test_file_fd);
	zassert_equal(0, fstat(test_file_fd, &buf));
	zassert_equal(TEST_FILE_SIZE, buf.st_size);
	zassert_equal(S_IFREG, buf.st_mode & S_IFMT);
	close(test_file_fd);

	zassert_not_equal(-1, dir_file_fd);
	zassert_equal(0, fstat(dir_file_fd, &buf));
	zassert_equal(TEST_DIR_FILE_SIZE, buf.st_size);
	zassert_equal(S_IFREG, buf.st_mode & S_IFMT);
	close(dir_file_fd);

	zassert_not_equal(-1, empty_file_fd);
	zassert_equal(0, fstat(empty_file_fd, &buf));
	zassert_equal(0, buf.st_size);
	zassert_equal(S_IFREG, buf.st_mode & S_IFMT);
	close(empty_file_fd);
}

/**
 * @brief Test fstat command on dir
 *
 * @details Tests if we can retrieve stastics for a directory.
 */
ZTEST(posix_fs_stat_test, test_fs_fstat_dir)
{
	struct stat buf;

	int fd = open(TEST_DIR, O_RDONLY);

	/*
	 * if this failed it means open doesn't support directories
	 * so skip the rest of the test
	 */
	if (fd == -1) {
		ztest_test_skip();
	}

	zassert_equal(0, fstat(fd, &buf));
	zassert_equal(0, buf.st_size);
	zassert_equal(S_IFDIR, buf.st_mode & S_IFMT);
	close(fd);
}
