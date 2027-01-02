/*
 * Copyright (c) 2026 Yunjie Ye
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <fmtmsg.h>
#include <string.h>

#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include <zephyr/ztest.h>

#define TEST_SHM_MODE 384 /* S_IRUSR | S_IWUSR */

static int shm_create(const char *name, off_t size)
{
	int fd;

	fd = shm_open(name, O_CREAT | O_RDWR, TEST_SHM_MODE);
	zassert_true(fd >= 0, "shm_open failed (%d)", errno);

	zassert_ok(ftruncate(fd, size), "ftruncate failed (%d)", errno);

	return fd;
}

static void shm_destroy(int fd, const char *name)
{
	zassert_ok(close(fd), "close failed (%d)", errno);
	zassert_ok(shm_unlink(name), "shm_unlink failed (%d)", errno);
}

ZTEST(xsi_device_io, test_zero_length)
{
	struct iovec iov = {
		.iov_base = NULL,
		.iov_len = 0,
	};
	int fd;

	fd = shm_create("/uio_zero", 16);

	zassert_equal(readv(fd, &iov, 1), 0, "zero-length readv should return 0");
	zassert_equal(writev(fd, &iov, 1), 0, "zero-length writev should return 0");
	zassert_equal(lseek(fd, 0, SEEK_CUR), 0, "zero-length transfer moved the offset");

	shm_destroy(fd, "/uio_zero");
}

ZTEST(xsi_device_io, test_writev)
{
	static const char part0[] = "abc";
	static const char part1[] = "de";
	static const char part2[] = "fghi";
	struct iovec iov[] = {
		{ .iov_base = (void *)part0, .iov_len = sizeof(part0) - 1 },
		{ .iov_base = NULL, .iov_len = 0 },
		{ .iov_base = (void *)part1, .iov_len = sizeof(part1) - 1 },
		{ .iov_base = (void *)part2, .iov_len = sizeof(part2) - 1 },
	};
	char buf[16] = { 0 };
	int fd;

	fd = shm_create("/uio_writev", 64);

	zassert_equal(writev(fd, iov, ARRAY_SIZE(iov)), 9, "writev failed (%d)", errno);
	zassert_equal(lseek(fd, 0, SEEK_CUR), 9, "writev did not advance the file offset");

	zassert_ok(lseek(fd, 0, SEEK_SET), "lseek failed (%d)", errno);
	zassert_equal(read(fd, buf, 9), 9, "read failed (%d)", errno);
	zassert_mem_equal(buf, "abcdefghi", 9);

	shm_destroy(fd, "/uio_writev");
}

ZTEST(xsi_device_io, test_writev_short_write)
{
	static const char part0[] = "abc";
	static const char part1[] = "defg";
	struct iovec iov[] = {
		{ .iov_base = (void *)part0, .iov_len = sizeof(part0) - 1 },
		{ .iov_base = (void *)part1, .iov_len = sizeof(part1) - 1 },
	};
	char buf[8] = { 0 };
	int fd;

	/* The shm object is smaller than the sum of the iovecs. */
	fd = shm_create("/uio_short_write", 5);

	zassert_equal(writev(fd, iov, ARRAY_SIZE(iov)), 5, "writev should stop at end of file");
	zassert_equal(lseek(fd, 0, SEEK_CUR), 5, "writev did not advance the file offset");

	zassert_ok(lseek(fd, 0, SEEK_SET), "lseek failed (%d)", errno);
	zassert_equal(read(fd, buf, 5), 5, "read failed (%d)", errno);
	zassert_mem_equal(buf, "abcde", 5);

	shm_destroy(fd, "/uio_short_write");
}

ZTEST(xsi_device_io, test_readv)
{
	static const char payload[] = "abcdefghi";
	char buf0[3];
	char buf1[2];
	char buf2[4];
	struct iovec iov[] = {
		{ .iov_base = buf0, .iov_len = sizeof(buf0) },
		{ .iov_base = NULL, .iov_len = 0 },
		{ .iov_base = buf1, .iov_len = sizeof(buf1) },
		{ .iov_base = buf2, .iov_len = sizeof(buf2) },
	};
	int fd;

	fd = shm_create("/uio_readv", 64);
	zassert_equal(write(fd, payload, sizeof(payload) - 1), 9, "write failed (%d)", errno);
	zassert_ok(lseek(fd, 0, SEEK_SET), "lseek failed (%d)", errno);

	zassert_equal(readv(fd, iov, ARRAY_SIZE(iov)), 9, "readv failed (%d)", errno);
	zassert_equal(lseek(fd, 0, SEEK_CUR), 9, "readv did not advance the file offset");

	zassert_mem_equal(buf0, "abc", sizeof(buf0));
	zassert_mem_equal(buf1, "de", sizeof(buf1));
	zassert_mem_equal(buf2, "fghi", sizeof(buf2));

	shm_destroy(fd, "/uio_readv");
}

ZTEST(xsi_device_io, test_readv_short_read)
{
	static const char payload[] = "abcde";
	char buf0[3];
	char buf1[3] = { 0x5a, 0x5a, 0x5a };
	struct iovec iov[] = {
		{ .iov_base = buf0, .iov_len = sizeof(buf0) },
		{ .iov_base = buf1, .iov_len = sizeof(buf1) },
	};
	int fd;

	fd = shm_create("/uio_short", sizeof(payload) - 1);
	zassert_equal(write(fd, payload, sizeof(payload) - 1), 5, "write failed (%d)", errno);
	zassert_ok(lseek(fd, 0, SEEK_SET), "lseek failed (%d)", errno);

	/* A short read stops the scatter/gather loop. */
	zassert_equal(readv(fd, iov, ARRAY_SIZE(iov)), 5, "readv returned the wrong length");
	zassert_mem_equal(buf0, "abc", sizeof(buf0));
	zassert_mem_equal(buf1, "de", 2);
	zassert_equal(buf1[2], 0x5a, "readv wrote past the short read");

	/* At end of file readv() returns 0. */
	zassert_equal(readv(fd, iov, ARRAY_SIZE(iov)), 0, "readv should return 0 at EOF");

	shm_destroy(fd, "/uio_short");
}

ZTEST(xsi_device_io, test_bad_fd)
{
	char byte;
	struct iovec iov = {
		.iov_base = &byte,
		.iov_len = sizeof(byte),
	};

	errno = 0;
	zassert_equal(readv(-1, &iov, 1), -1);
	zassert_equal(errno, EBADF);

	errno = 0;
	zassert_equal(writev(-1, &iov, 1), -1);
	zassert_equal(errno, EBADF);
}

ZTEST(xsi_device_io, test_fmtmsg)
{
	/* No display requested: succeeds without writing anything. */
	zassert_equal(fmtmsg(MM_NULLMC, MM_NULLLBL, MM_NOSEV, MM_NULLTXT, MM_NULLACT,
			     MM_NULLTAG),
		      MM_OK);

	/* A display request with no strings is still valid input. */
	zassert_equal(fmtmsg(MM_PRINT | MM_SOFT | MM_APPL | MM_RECOVER, MM_NULLLBL,
			     MM_NOSEV, MM_NULLTXT, MM_NULLACT, MM_NULLTAG),
		      MM_OK);

	/* A complete message is either written or rejected by the stream. */
	int ret = fmtmsg(MM_PRINT, "label", MM_ERROR, "text", "action", "tag");

	zassert_true(ret == MM_OK || ret == MM_NOMSG);
}

static void *xsi_device_io_setup(void)
{
	return NULL;
}

ZTEST_SUITE(xsi_device_io, NULL, xsi_device_io_setup, NULL, NULL, NULL);
