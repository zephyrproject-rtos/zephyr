/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/fs/fs.h>
#include <zephyr/fs/tmpfs.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define MNT  "/tmp"
#define MNT2 "/run"
/* pages of a bounded mount: its record, a page of nodes and a few of contents */
#define BOUND_PAGES 8

static struct fs_mount_t tmpfs_mnt = {
	.type = FS_TMPFS,
	.mnt_point = MNT,
};

static struct fs_tmpfs bounded_opts;
static struct fs_mount_t bounded_mnt = {
	.type = FS_TMPFS,
	.mnt_point = MNT2,
	.fs_data = &bounded_opts,
};

/* the tree's common file system tests that do not expect a mount to persist */
void test_fs_dirops(void);
void test_fs_open_flags(void);
struct fs_mount_t *fs_dirops_test_mp = &tmpfs_mnt;
char *test_fs_open_flags_file_path = MNT "/open_flags_file";

static void write_all(const char *path, const void *data, size_t len, fs_mode_t flags)
{
	struct fs_file_t f;

	fs_file_t_init(&f);
	zassert_equal(fs_open(&f, path, FS_O_WRITE | FS_O_CREATE | flags), 0, "open %s", path);
	zassert_equal(fs_write(&f, data, len), (ssize_t)len, "write %s", path);
	zassert_equal(fs_close(&f), 0);
}

static ssize_t read_all(const char *path, void *buf, size_t len)
{
	struct fs_file_t f;
	ssize_t n;

	fs_file_t_init(&f);
	zassert_equal(fs_open(&f, path, FS_O_READ), 0, "open %s", path);
	n = fs_read(&f, buf, len);
	zassert_equal(fs_close(&f), 0);

	return n;
}

ZTEST(tmpfs, test_dirops)
{
	test_fs_dirops();
}

ZTEST(tmpfs, test_open_flags)
{
	zassert_equal(fs_mount(&tmpfs_mnt), 0);
	test_fs_open_flags();
	zassert_equal(fs_unmount(&tmpfs_mnt), 0);
}

ZTEST(tmpfs, test_rename)
{
	struct fs_dirent ent;
	char buf[8];

	zassert_equal(fs_mount(&tmpfs_mnt), 0);
	zassert_equal(fs_mkdir(MNT "/a"), 0);
	zassert_equal(fs_mkdir(MNT "/a/sub"), 0);
	zassert_equal(fs_mkdir(MNT "/empty"), 0);
	write_all(MNT "/one", "1", 1, 0);
	write_all(MNT "/two", "2", 1, 0);
	/* a file over an existing file replaces it */
	zassert_equal(fs_rename(MNT "/one", MNT "/two"), 0);
	zassert_equal(fs_stat(MNT "/one", &ent), -ENOENT);
	zassert_equal(read_all(MNT "/two", buf, sizeof(buf)), 1);
	zassert_equal(buf[0], '1');
	/* a file over a directory, a directory over a file: refused */
	zassert_equal(fs_rename(MNT "/two", MNT "/empty"), -EISDIR);
	zassert_equal(fs_rename(MNT "/empty", MNT "/two"), -ENOTDIR);
	/* a directory over an empty directory replaces it; a full one is kept */
	zassert_equal(fs_rename(MNT "/a", MNT "/empty"), 0);
	zassert_equal(fs_stat(MNT "/empty/sub", &ent), 0);
	zassert_equal(fs_mkdir(MNT "/other"), 0);
	zassert_equal(fs_rename(MNT "/other", MNT "/empty"), -ENOTEMPTY);
	/* never into itself */
	zassert_equal(fs_rename(MNT "/empty", MNT "/empty/sub/inner"), -EINVAL);
	/* a move across directories */
	zassert_equal(fs_rename(MNT "/two", MNT "/empty/sub/two"), 0);
	zassert_equal(read_all(MNT "/empty/sub/two", buf, sizeof(buf)), 1);
	zassert_equal(fs_unmount(&tmpfs_mnt), 0);
}

ZTEST(tmpfs, test_unlink_open)
{
	struct fs_file_t f;
	struct fs_dir_t d;
	struct fs_dirent ent;
	char buf[8];

	zassert_equal(fs_mount(&tmpfs_mnt), 0);
	/* an open directory goes the same way once it is empty */
	zassert_equal(fs_mkdir(MNT "/dir"), 0);
	write_all(MNT "/dir/f", "x", 1, 0);
	fs_dir_t_init(&d);
	zassert_equal(fs_opendir(&d, MNT "/dir"), 0);
	zassert_equal(fs_unlink(MNT "/dir"), -ENOTEMPTY);
	zassert_equal(fs_unlink(MNT "/dir/f"), 0);
	zassert_equal(fs_unlink(MNT "/dir"), 0);
	zassert_equal(fs_stat(MNT "/dir", &ent), -ENOENT);
	zassert_equal(fs_readdir(&d, &ent), 0);
	zassert_equal(ent.name[0], '\0');
	zassert_equal(fs_closedir(&d), 0);
	write_all(MNT "/gone", "still", 5, 0);
	fs_file_t_init(&f);
	zassert_equal(fs_open(&f, MNT "/gone", FS_O_READ), 0);
	/* the name goes at once, the bytes with the last handle */
	zassert_equal(fs_unlink(MNT "/gone"), 0);
	zassert_equal(fs_stat(MNT "/gone", &ent), -ENOENT);
	zassert_equal(fs_read(&f, buf, sizeof(buf)), 5);
	zassert_mem_equal(buf, "still", 5);
	/* the mount is busy while a handle is open */
	zassert_equal(fs_unmount(&tmpfs_mnt), -EBUSY);
	zassert_equal(fs_close(&f), 0);
	zassert_equal(fs_unmount(&tmpfs_mnt), 0);
}

ZTEST(tmpfs, test_sparse_and_large)
{
	const size_t page = CONFIG_TMPFS_PAGE_SIZE;
	/* past the direct pages and the indirect table, when memory allows */
	const size_t far = (4 + page / sizeof(void *) + 2) * page;
	struct fs_file_t f;
	struct fs_statvfs vfs;
	uint8_t pattern[64];
	uint8_t buf[64];
	size_t written = 0;
	ssize_t n;

	for (size_t i = 0; i < sizeof(pattern); i++) {
		pattern[i] = (uint8_t)i;
	}
	zassert_equal(fs_mount(&tmpfs_mnt), 0);
	zassert_equal(fs_statvfs(MNT, &vfs), 0);
	zassert_equal(vfs.f_bsize, page);

	fs_file_t_init(&f);
	zassert_equal(fs_open(&f, MNT "/big", FS_O_RDWR | FS_O_CREATE), 0);
	/* a hole: the size grows, no page is spent, and it reads as zeros */
	zassert_equal(fs_truncate(&f, 3 * page + 7), 0);
	zassert_equal(fs_seek(&f, page + 3, FS_SEEK_SET), 0);
	zassert_equal(fs_read(&f, buf, sizeof(buf)), (ssize_t)sizeof(buf));
	for (size_t i = 0; i < sizeof(buf); i++) {
		zassert_equal(buf[i], 0, "a hole reads as zero");
	}
	/* one page's worth of pattern, on a page boundary and across one */
	zassert_equal(fs_seek(&f, 2 * page - 32, FS_SEEK_SET), 0);
	zassert_equal(fs_write(&f, pattern, sizeof(pattern)), (ssize_t)sizeof(pattern));
	zassert_equal(fs_seek(&f, 2 * page - 32, FS_SEEK_SET), 0);
	zassert_equal(fs_read(&f, buf, sizeof(buf)), (ssize_t)sizeof(buf));
	zassert_mem_equal(buf, pattern, sizeof(buf), "a write across a page boundary");

	/* as far as memory goes, up to the double-indirect range */
	for (size_t off = 4 * page; off < far; off += page) {
		zassert_equal(fs_seek(&f, off, FS_SEEK_SET), 0);
		n = fs_write(&f, pattern, sizeof(pattern));
		if (n == -ENOSPC) {
			break;
		}
		zassert_equal(n, (ssize_t)sizeof(pattern), "write at %zu", off);
		written = off;
	}
	TC_PRINT("%zu pages of %zu bytes in the file\n", written / page + 1, page);
	if (written >= 4 * page) {
		zassert_equal(fs_seek(&f, written, FS_SEEK_SET), 0);
		zassert_equal(fs_read(&f, buf, sizeof(buf)), (ssize_t)sizeof(buf));
		zassert_mem_equal(buf, pattern, sizeof(buf), "the last page written");
	}
	/* shrinking frees the tail and the tables it no longer needs */
	zassert_equal(fs_truncate(&f, page + 1), 0);
	zassert_equal(fs_seek(&f, 0, FS_SEEK_END), 0);
	zassert_equal(fs_tell(&f), (off_t)(page + 1));
	zassert_equal(fs_close(&f), 0);
	zassert_equal(fs_statvfs(MNT, &vfs), 0);
	zassert_equal(fs_unlink(MNT "/big"), 0);
	/* a page given back is zero when it next backs a hole */
	write_all(MNT "/used", pattern, sizeof(pattern), 0);
	zassert_equal(fs_unlink(MNT "/used"), 0);
	fs_file_t_init(&f);
	zassert_equal(fs_open(&f, MNT "/hole", FS_O_RDWR | FS_O_CREATE), 0);
	zassert_equal(fs_seek(&f, page - 1, FS_SEEK_SET), 0);
	zassert_equal(fs_write(&f, pattern, 1), 1);
	zassert_equal(fs_seek(&f, 0, FS_SEEK_SET), 0);
	zassert_equal(fs_read(&f, buf, sizeof(buf)), (ssize_t)sizeof(buf));
	for (size_t i = 0; i < sizeof(buf); i++) {
		zassert_equal(buf[i], 0, "a reused page reads as zero");
	}
	zassert_equal(fs_close(&f), 0);
	zassert_equal(fs_unlink(MNT "/hole"), 0);
	zassert_equal(fs_unmount(&tmpfs_mnt), 0);
}

ZTEST(tmpfs, test_bounded)
{
	struct fs_statvfs vfs;
	struct fs_file_t f;
	uint8_t page[CONFIG_TMPFS_PAGE_SIZE > 256 ? 256 : CONFIG_TMPFS_PAGE_SIZE];
	ssize_t n;
	size_t total = 0;

	bounded_opts = (struct fs_tmpfs){.size = BOUND_PAGES * CONFIG_TMPFS_PAGE_SIZE};
	zassert_equal(fs_mount(&bounded_mnt), 0);
	zassert_equal(fs_statvfs(MNT2, &vfs), 0);
	zassert_equal(vfs.f_blocks, BOUND_PAGES);
	zassert_true(vfs.f_bfree < vfs.f_blocks, "the mount record and the root node count");
	(void)memset(page, 0xa5, sizeof(page));
	fs_file_t_init(&f);
	zassert_equal(fs_open(&f, MNT2 "/fill", FS_O_WRITE | FS_O_CREATE), 0);
	do {
		n = fs_write(&f, page, sizeof(page));
		if (n > 0) {
			total += (size_t)n;
		}
	} while (n == (ssize_t)sizeof(page));
	zassert_equal(n, -ENOSPC, "the bound holds: %zd after %zu bytes", n, total);
	zassert_true(total < (size_t)BOUND_PAGES * CONFIG_TMPFS_PAGE_SIZE);
	zassert_equal(fs_close(&f), 0);
	zassert_equal(fs_statvfs(MNT2, &vfs), 0);
	zassert_equal(vfs.f_bfree, 0);
	zassert_equal(fs_unlink(MNT2 "/fill"), 0);
	zassert_equal(fs_statvfs(MNT2, &vfs), 0);
	zassert_true(vfs.f_bfree > 0, "unlinking gives the pages back");
	zassert_equal(fs_unmount(&bounded_mnt), 0);
	zassert_is_null(bounded_opts.data, "unmounting forgets the record");

	/* a bound below the record and one page of nodes leaves nothing to mount */
	bounded_opts = (struct fs_tmpfs){.size = CONFIG_TMPFS_PAGE_SIZE};
	zassert_equal(fs_mount(&bounded_mnt), -ENOSPC);
}

ZTEST(tmpfs, test_mount_options)
{
	struct fs_statvfs vfs;
	struct fs_dirent ent;
	uint8_t buf[2];

	/* two mounts side by side, one with the defaults and one with its own options */
	bounded_opts = (struct fs_tmpfs){.size = BOUND_PAGES * CONFIG_TMPFS_PAGE_SIZE};
	zassert_equal(fs_mount(&tmpfs_mnt), 0);
	zassert_equal(fs_mount(&bounded_mnt), 0);
	zassert_equal(fs_statvfs(MNT2, &vfs), 0);
	zassert_equal(vfs.f_blocks, BOUND_PAGES);
	zassert_equal(fs_statvfs(MNT, &vfs), 0);
	zassert_true(vfs.f_blocks > BOUND_PAGES, "the default is a share of memory: %lu",
		     (unsigned long)vfs.f_blocks);

	write_all(MNT2 "/f", "x", 1, 0);
	zassert_equal(fs_stat(MNT "/f", &ent), -ENOENT, "the mounts share nothing");
	zassert_equal(read_all(MNT2 "/f", buf, sizeof(buf)), 1);

	zassert_equal(fs_unmount(&bounded_mnt), 0);
	zassert_equal(fs_unmount(&tmpfs_mnt), 0);
}

/* a failed test leaves its mount behind: the next one starts unmounted */
static void after(void *fixture)
{
	ARG_UNUSED(fixture);
	(void)fs_unmount(&tmpfs_mnt);
	(void)fs_unmount(&bounded_mnt);
}

ZTEST_SUITE(tmpfs, NULL, NULL, NULL, after, NULL);
