/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <setjmp.h>
#include <string.h>

#include <ff.h>
#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/internal/fdtable_priv.h>
#include <zephyr/sys/thread.h>
#include <zephyr/sys/zvfs.h>
#include <zephyr/sys/zvfs_fs.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_error_hook.h>

#include <kernel_internal.h>

#define MNT   "/RAM:"
#define TFILE MNT "/mapped.bin"
#define KFILE MNT "/kept.bin"
#define PAGE  CONFIG_ZVFS_MMAP_PAGE_SIZE

/* the fixture file holds this many full pages, plus half a page */
#define FILE_PAGES 3
#define FILE_SIZE  (FILE_PAGES * PAGE + PAGE / 2)
#define FILE_SPAN  ((FILE_PAGES + 1) * PAGE)

#define RW (ZVFS_PROT_READ | ZVFS_PROT_WRITE)

static FATFS fat_fs;
static struct fs_mount_t fs_mnt = {
	.type = FS_FATFS,
	.mnt_point = MNT,
	.fs_data = &fat_fs,
};

#ifdef CONFIG_FILE_SYSTEM_TMPFS
/* a file system that lends its own pages to the mappings of its files */
#define LFILE "/tmp/lent.bin"

static struct fs_mount_t tmp_mnt = {
	.type = FS_TMPFS,
	.mnt_point = "/tmp",
};
#endif /* CONFIG_FILE_SYSTEM_TMPFS */

static inline uint8_t file_byte(size_t i)
{
	return (uint8_t)(i * 7 + (i >> 8));
}

static void expect_file_byte(int fd, size_t off, uint8_t expected)
{
	uint8_t b = ~expected;

	zassert_equal(zvfs_read_offset(fd, &b, 1, &off), 1, "read at %zu failed: %d", off, errno);
	zassert_equal(b, expected, "file[%zu] is 0x%02x, expected 0x%02x", off, b, expected);
}

static void write_file_byte(int fd, size_t off, uint8_t b)
{
	zassert_equal(zvfs_write_offset(fd, &b, 1, &off), 1, "write at %zu failed: %d", off, errno);
}

static void expect_mapped_file(const uint8_t *p, size_t off, size_t len)
{
	for (size_t i = 0; i < len; ++i) {
		zassert_equal(p[i], file_byte(off + i), "mapping[%zu] is 0x%02x, expected 0x%02x",
			      i, p[i], file_byte(off + i));
	}
}

static int open_file(int flags)
{
	int fd = zvfs_open(TFILE, flags, 0600);

	zassert_true(fd >= 0, "zvfs_open(%s, %#x) failed: %d", TFILE, flags, errno);

	return fd;
}

static void *map(size_t len, int prot, int flags, int fd, size_t off)
{
	void *p = NULL;

	zassert_ok(zvfs_mmap(len, prot, flags, fd, off, &p), "zvfs_mmap() failed: %d", errno);
	zassert_not_null(p);
	zassert_true(((uintptr_t)p % PAGE) == 0, "%p is not page aligned", p);

	return p;
}

static void expect_mmap_error(size_t len, int prot, int flags, int fd, size_t off, int err)
{
	void *p = NULL;

	errno = 0;
	zassert_equal(zvfs_mmap(len, prot, flags, fd, off, &p), -1);
	zassert_equal(errno, err, "errno %d, expected %d", errno, err);
}

#ifdef CONFIG_MEM_BUS_FAULT_HOOK
static ZTEST_BMEM jmp_buf bus_env;
static ZTEST_BMEM struct k_sig_set bus_mask;
static ZTEST_BMEM volatile int bus_signo;
static ZTEST_BMEM volatile int bus_code;
static ZTEST_BMEM void *volatile bus_addr;

static void bus_handler(int sig, struct k_sig_info *info, void *ucontext)
{
	ARG_UNUSED(ucontext);

	bus_signo = sig;
	bus_code = info->code;
	bus_addr = info->addr;
	zassert_ok(k_sig_abandon(&bus_mask));
	longjmp(bus_env, 1);
}

/* a read of @a p is a bus error at @a p */
static bool read_faults(volatile uint8_t *p)
{
	bus_signo = 0;
	if (setjmp(bus_env) == 0) {
		(void)*p;
		return false;
	}
	zassert_equal(bus_signo, K_SIG_BUS, "signal %d", bus_signo);
	zassert_equal(bus_code, K_BUS_ADRERR, "code %d", bus_code);
	zassert_equal(bus_addr, (void *)p, "address %p, not %p", bus_addr, p);

	return true;
}

/* the pages wholly past the end of the file are a bus error to touch, and follow truncation */
static void mmap_past_eof(int fd)
{
	const size_t len = FILE_SPAN + 2 * PAGE;
	struct k_sig_action act = {.handler = bus_handler};
	uint8_t *p;

	zassert_ok(k_sig_mask(K_SIG_SETMASK, NULL, &bus_mask));
	zassert_ok(k_sig_action(K_SIG_BUS, &act, NULL));

	p = map(len, ZVFS_PROT_READ, ZVFS_MAP_SHARED, fd, 0);
	zassert_false(read_faults(p + FILE_SPAN - 1), "the page holding the end faulted");
	zassert_equal(p[FILE_SIZE], 0);
	zassert_true(read_faults(p + FILE_SPAN), "the first page past the end did not fault");
	zassert_true(read_faults(p + FILE_SPAN + PAGE + 7), "a later page did not fault");

	/* shrunk: the pages past the new end fault, the rest of the page holding it reads zero */
	zassert_ok(zvfs_ftruncate(fd, PAGE + PAGE / 2));
	zassert_equal(p[PAGE], file_byte(PAGE));
	zassert_equal(p[PAGE + PAGE / 2], 0);
	zassert_true(read_faults(p + 2 * PAGE), "a page past the new end did not fault");

	/* grown again: the pages are back, holding the zeros the file grew by */
	zassert_ok(zvfs_ftruncate(fd, FILE_SIZE));
	zassert_false(read_faults(p + 2 * PAGE), "a page within the grown file faulted");
	zassert_equal(p[2 * PAGE], 0);
	zassert_true(read_faults(p + FILE_SPAN), "the page past the end did not fault again");

	zassert_ok(zvfs_munmap(p, len));
	act.handler = K_SIG_DFL;
	zassert_ok(k_sig_action(K_SIG_BUS, &act, NULL));
}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */

#ifdef CONFIG_ZVFS_MMAP_FIXED
static void expect_fixed_error(void *at, size_t len, int prot, int flags, int fd, size_t off,
			       int err)
{
	void *p = at;

	errno = 0;
	zassert_equal(zvfs_mmap(len, prot, flags | ZVFS_MAP_FIXED, fd, off, &p), -1,
		      "a fixed mapping at %p was made", at);
	zassert_equal(errno, err, "errno %d, expected %d", errno, err);
}

static void *map_fixed(void *at, size_t len, int prot, int flags, int fd, size_t off)
{
	void *p = at;

	zassert_ok(zvfs_mmap(len, prot, flags | ZVFS_MAP_FIXED, fd, off, &p),
		   "fixed mapping at %p failed: %d", at, errno);
	zassert_equal(p, at);

	return p;
}

/* mappings placed inside a reservation, an anonymous private mapping with no access, or over
 * any private mapping of the caller's, which they replace there
 */
static void mmap_fixed(int fd)
{
	const bool count = !k_is_user_context();
	size_t before = count ? k_mem_free_get() : 0;
	uint8_t *span = map(4 * PAGE, ZVFS_PROT_NONE, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	uint8_t *file = map(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0);

	/* outside any mapping, unaligned, shared, past the end */
	expect_fixed_error(span + 4 * PAGE, PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0, ENOMEM);
	expect_fixed_error(span + 1, PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0, EINVAL);
	expect_fixed_error(span, PAGE, ZVFS_PROT_READ, ZVFS_MAP_SHARED, fd, 0, EINVAL);
	expect_fixed_error(span + 3 * PAGE, 2 * PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0,
			   ENOMEM);
	/* over a mapping with access: replaced, as a dynamic linker lays a library's segments */
	map_fixed(file, PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, PAGE);
	expect_mapped_file(file, PAGE, PAGE);
	zassert_ok(zvfs_munmap(file, PAGE));

	/* the file's second page at the second page of the span, zeros at the third */
	map_fixed(span + PAGE, PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, PAGE);
	expect_mapped_file(span + PAGE, PAGE, PAGE);
	map_fixed(span + 2 * PAGE, PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	zassert_equal(span[2 * PAGE], 0);
	span[2 * PAGE + 5] = 7;
	zassert_equal(span[2 * PAGE + 5], 7);
	/* a placed mapping is replaced like the reservation; the rest of it still is one */
	map_fixed(span + PAGE, PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0);
	expect_mapped_file(span + PAGE, 0, PAGE);
	map_fixed(span, PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0);
	expect_mapped_file(span, 0, PAGE);
	map_fixed(span + 3 * PAGE, PAGE, ZVFS_PROT_READ | ZVFS_PROT_EXEC, ZVFS_MAP_PRIVATE, fd,
		  2 * PAGE);
	expect_mapped_file(span + 3 * PAGE, 2 * PAGE, PAGE);
	zassert_equal(span[2 * PAGE + 5], 7, "placing around the anonymous page lost its data");
	map_fixed(span, PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, PAGE);
	expect_mapped_file(span, PAGE, PAGE);

	/* the pieces go one by one; the range goes with the last of them */
	zassert_ok(zvfs_munmap(span + PAGE, 2 * PAGE));
	zassert_ok(zvfs_munmap(span, PAGE));
	zassert_ok(zvfs_munmap(span + 3 * PAGE, PAGE));
	if (count) {
		zassert_equal(k_mem_free_get(), before,
			      "%zd bytes of frames after the fixed mappings",
			      (ssize_t)before - (ssize_t)k_mem_free_get());
	}
	/* a reservation taken whole, and one unmapped with a mapping still in it */
	span = map(2 * PAGE, ZVFS_PROT_NONE, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	map_fixed(span, 2 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	span[PAGE] = 1;
	zassert_ok(zvfs_munmap(span, 2 * PAGE));
	span = map(2 * PAGE, ZVFS_PROT_NONE, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	map_fixed(span + PAGE, PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0);
	zassert_ok(zvfs_munmap(span, 2 * PAGE));
	if (count) {
		zassert_equal(k_mem_free_get(), before,
			      "%zd bytes of frames after the reservations",
			      (ssize_t)before - (ssize_t)k_mem_free_get());
	}
}
#endif /* CONFIG_ZVFS_MMAP_FIXED */

#ifdef CONFIG_ZVFS_PAGE_CACHE
/* the mappings of a file share its pages; a private mapping copies a page on its first write */
static void mmap_shared_pages(int fd)
{
	const bool count = !k_is_user_context();
	int fd2 = open_file(ZVFS_O_RDWR);
	size_t free_before = count ? k_mem_free_get() : 0;
	size_t free_one;
	uint8_t *a;
	uint8_t *b;
	uint8_t *c;

	if (count) {
		/* an anonymous private mapping takes a frame per page written, none before */
		uint8_t *z = map(4 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);

		zassert_equal(k_mem_free_get(), free_before, "an untouched mapping took frames");
		for (size_t i = 0; i < 4 * PAGE; i += PAGE / 2) {
			zassert_equal(z[i], 0, "anonymous page not zero at %zu", i);
		}
		z[PAGE + 3] = 1;
		zassert_equal(k_mem_free_get(), free_before - PAGE,
			      "the first write took %zu bytes",
			      free_before - k_mem_free_get());
		zassert_equal(z[PAGE + 3], 1);
		zassert_equal(z[PAGE], 0);
		zassert_equal(z[2 * PAGE], 0);
		z[3 * PAGE] = 2;
		zassert_equal(k_mem_free_get(), free_before - 2 * PAGE);
		zassert_equal(z[3 * PAGE], 2);
		zassert_ok(zvfs_munmap(z, 4 * PAGE));
		zassert_equal(k_mem_free_get(), free_before, "the anonymous frames were not freed");
	}

	a = map(FILE_SPAN, RW, ZVFS_MAP_SHARED, fd, 0);
	free_one = count ? k_mem_free_get() : 0;
	b = map(FILE_SPAN, RW, ZVFS_MAP_SHARED, fd2, 0);
	c = map(FILE_SPAN, RW, ZVFS_MAP_PRIVATE, fd, 0);

	if (count) {
		/* the first mapping read the file onto frames, any kept ones gone with the open for
		 * writing above; the others took none
		 */
		zassert_true(free_before - free_one >= FILE_SPAN, "%zu bytes for the pages",
			     free_before - free_one);
		zassert_equal(k_mem_free_get(), free_one,
			      "another mapping of the file took frames");
	}

	/* a store through one shared mapping is in the other, of another open, at once ... */
	a[5] = (uint8_t)~file_byte(5);
	zassert_equal(b[5], (uint8_t)~file_byte(5));
	/* ... and in a page of the private mapping that it has not written */
	zassert_equal(c[5], (uint8_t)~file_byte(5));

	/*
	 * a private write copies its page: one frame, seen by nobody else, the other pages shared
	 */
	c[PAGE + 1] = 0x77;
	if (count) {
		zassert_equal(k_mem_free_get(), free_one - PAGE, "the copy took %zu bytes",
			      free_one - k_mem_free_get());
	}
	zassert_equal(a[PAGE + 1], file_byte(PAGE + 1));
	zassert_equal(c[PAGE + 1], 0x77);
	a[PAGE + 2] = 0x55;
	zassert_equal(c[PAGE + 2], file_byte(PAGE + 2), "the copy followed the file's page");
	a[2 * PAGE] = 0x66;
	zassert_equal(c[2 * PAGE], 0x66, "a page the private mapping shares did not follow");

	a[5] = file_byte(5);
	a[PAGE + 2] = file_byte(PAGE + 2);
	a[2 * PAGE] = file_byte(2 * PAGE);
	zassert_ok(zvfs_munmap(c, FILE_SPAN));
	if (count) {
		zassert_equal(k_mem_free_get(), free_one, "the copy was not freed");
	}
	zassert_ok(zvfs_munmap(b, FILE_SPAN));
	zassert_ok(zvfs_munmap(a, FILE_SPAN));
	if (count) {
		zassert_equal(k_mem_free_get(),
			      IS_ENABLED(CONFIG_ZVFS_PAGE_CACHE_RETAIN) ? free_one : free_before,
			      "the file's pages were not %s",
			      IS_ENABLED(CONFIG_ZVFS_PAGE_CACHE_RETAIN) ? "kept" : "freed");
	}
	zassert_ok(zvfs_close(fd2));
	expect_file_byte(fd, 5, file_byte(5));
}

#ifdef CONFIG_FILE_SYSTEM_TMPFS
/*
 * The mappings of a file whose file system lends its pages use them in place: no frames of
 * the cache's, read() and write() see a store through a mapping at once and the other way
 * round, a private mapping still copies a page on its first write, and a cut takes the pages
 * past the new end back. Kernel mode: frames.
 */
static void mmap_lent_pages(void)
{
	const bool count = !k_is_user_context();
	int fd = zvfs_open(LFILE, ZVFS_O_RDWR | ZVFS_O_CREAT | ZVFS_O_TRUNC, 0600);
	uint8_t buf[64];
	size_t free_before;
	uint8_t *a;
	uint8_t *c;

	zassert_true(fd >= 0, "open %s: %d", LFILE, errno);
	for (size_t pos = 0; pos < FILE_SIZE; pos += sizeof(buf)) {
		size_t n = MIN(sizeof(buf), FILE_SIZE - pos);

		for (size_t i = 0; i < n; ++i) {
			buf[i] = file_byte(pos + i);
		}
		zassert_equal(zvfs_write(fd, buf, n), (ssize_t)n);
	}
	free_before = count ? k_mem_free_get() : 0;

	a = map(FILE_SPAN, RW, ZVFS_MAP_SHARED, fd, 0);
	if (count) {
		zassert_equal(k_mem_free_get(), free_before, "the mapping took %zd bytes of frames",
			      (ssize_t)free_before - (ssize_t)k_mem_free_get());
	}
	expect_mapped_file(a, 0, FILE_SIZE);
	write_file_byte(fd, 7, 0xa1);
	zassert_equal(a[7], 0xa1, "a write() is not in the mapping");
	a[PAGE + 9] = 0xb2;
	expect_file_byte(fd, PAGE + 9, 0xb2);

	c = map(FILE_SPAN, RW, ZVFS_MAP_PRIVATE, fd, 0);
	zassert_equal(c[PAGE + 9], 0xb2);
	c[2 * PAGE] = 0x33;
	if (count) {
		zassert_equal(k_mem_free_get(), free_before - PAGE, "the copy took %zd bytes",
			      (ssize_t)free_before - (ssize_t)k_mem_free_get());
	}
	expect_file_byte(fd, 2 * PAGE, file_byte(2 * PAGE));
	zassert_ok(zvfs_munmap(c, FILE_SPAN));
	if (count) {
		zassert_equal(k_mem_free_get(), free_before, "the copy was not freed");
	}

	/* a cut: the page before it is the file's still, the ones past it are zeros to grow into */
	zassert_ok(zvfs_ftruncate(fd, PAGE + PAGE / 2));
	zassert_equal(a[PAGE + 9], 0xb2);
	a[PAGE + 10] = 0xc3;
	expect_file_byte(fd, PAGE + 10, 0xc3);
	zassert_ok(zvfs_ftruncate(fd, FILE_SIZE));
	zassert_equal(a[2 * PAGE], 0, "a page past the cut is not zero");
	zassert_ok(zvfs_munmap(a, FILE_SPAN));

	zassert_ok(zvfs_close(fd));
	zassert_ok(zvfs_unlink(LFILE));
}
#endif /* CONFIG_FILE_SYSTEM_TMPFS */

#ifdef CONFIG_ZVFS_PAGE_CACHE_RETAIN
/* a file's pages outlive its last mapping, until the file changes or goes; kernel mode: frames */
static void mmap_retained(void)
{
	static const uint8_t tail[6] = {0, 0, 0, 0, 0, 0x5a};
	size_t free_before = k_mem_free_get();
	size_t free_mapped;
	uint8_t *p;
	int other;
	int fd = zvfs_open(KFILE, ZVFS_O_RDWR | ZVFS_O_CREAT | ZVFS_O_TRUNC, 0600);

	zassert_true(fd >= 0, "creating %s failed: %d", KFILE, errno);
	for (size_t i = 0; i < PAGE; i++) {
		write_file_byte(fd, i, file_byte(i));
	}
	/* FAT publishes a file's size on sync: the opens for writing below see it */
	zassert_ok(zvfs_fsync(fd));
	p = map(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0);
	expect_mapped_file(p, 0, PAGE);
	free_mapped = k_mem_free_get();
	zassert_true(free_before - free_mapped >= PAGE, "%zu bytes for the page",
		     free_before - free_mapped);
	zassert_ok(zvfs_munmap(p, PAGE));
	zassert_equal(k_mem_free_get(), free_mapped, "the page was not kept");

	/* the next mapping finds the page */
	p = map(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0);
	zassert_equal(k_mem_free_get(), free_mapped, "a mapping of a kept file took frames");
	expect_mapped_file(p, 0, PAGE);
	zassert_ok(zvfs_munmap(p, PAGE));

	/* a kept file opened for writing is read again, its size and time stamp unchanged or not */
	other = zvfs_open(KFILE, ZVFS_O_WRONLY, 0);
	zassert_true(other >= 0, "opening %s for writing failed: %d", KFILE, errno);
	zassert_equal(k_mem_free_get(), free_before, "%zd bytes kept past the open for writing",
		      (ssize_t)free_before - (ssize_t)k_mem_free_get());
	write_file_byte(other, 7, 0xa5);
	zassert_ok(zvfs_close(other));
	p = map(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0);
	zassert_equal(k_mem_free_get(), free_mapped, "%zd bytes for the page read again",
		      (ssize_t)free_before - (ssize_t)k_mem_free_get());
	expect_mapped_file(p, 0, 7);
	zassert_equal(p[7], 0xa5, "the rewritten file was not read again");
	expect_mapped_file(p + 8, 8, PAGE - 8);
	zassert_ok(zvfs_munmap(p, PAGE));
	other = zvfs_open(KFILE, ZVFS_O_WRONLY, 0);
	zassert_true(other >= 0, "opening %s for writing failed: %d", KFILE, errno);
	write_file_byte(other, 7, file_byte(7));
	zassert_ok(zvfs_close(other));

	/* a file that has grown is read again: two pages now, the kept one gone */
	zassert_equal(zvfs_lseek(fd, PAGE, ZVFS_SEEK_SET), PAGE);
	zassert_equal(zvfs_write(fd, tail, sizeof(tail)), (ssize_t)sizeof(tail));
	p = map(2 * PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0);
	zassert_equal(k_mem_free_get(), free_mapped - PAGE, "%zd bytes for the pages read again",
		      (ssize_t)free_mapped - (ssize_t)k_mem_free_get());
	expect_mapped_file(p, 0, PAGE);
	zassert_equal(p[PAGE + 5], 0x5a, "the grown file was not read again");
	zassert_ok(zvfs_munmap(p, 2 * PAGE));
	zassert_equal(k_mem_free_get(), free_mapped - PAGE, "the pages were not kept");

	/* the pages go with the name */
	zassert_ok(zvfs_close(fd));
	zassert_ok(zvfs_unlink(KFILE));
	zassert_equal(k_mem_free_get(), free_before, "%zd bytes kept past the unlink",
		      (ssize_t)free_before - (ssize_t)k_mem_free_get());
}
#endif /* CONFIG_ZVFS_PAGE_CACHE_RETAIN */
#endif /* CONFIG_ZVFS_PAGE_CACHE */

ZTEST_USER(zvfs_mmap, test_zvfs_mmap)
{
	int fd = open_file(ZVFS_O_RDWR);
	int other;
	uint8_t *p;
	uint8_t *q;

	/* arguments */
	expect_mmap_error(0, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, 0, EINVAL);
	expect_mmap_error(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE | ZVFS_MAP_SHARED, fd, 0, EINVAL);
	expect_mmap_error(PAGE, ZVFS_PROT_READ, 0, fd, 0, EINVAL);
	expect_mmap_error(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, fd, PAGE + 1, EINVAL);
	expect_mmap_error(PAGE, 0x80, ZVFS_MAP_PRIVATE, fd, 0, EINVAL);
	expect_mmap_error(PAGE, ZVFS_PROT_WRITE | ZVFS_PROT_EXEC, ZVFS_MAP_PRIVATE, fd, 0, ENOTSUP);

	/* the descriptor */
	other = open_file(ZVFS_O_RDONLY);
	zassert_ok(zvfs_close(other));
	expect_mmap_error(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, other, 0, EBADF);
	other = zvfs_open(MNT, ZVFS_O_RDONLY | ZVFS_O_DIRECTORY, 0);
	zassert_true(other >= 0, "opening the directory failed: %d", errno);
	expect_mmap_error(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, other, 0, ENODEV);
	zassert_ok(zvfs_close(other));
	other = open_file(ZVFS_O_WRONLY);
	expect_mmap_error(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE, other, 0, EACCES);
	zassert_ok(zvfs_close(other));
	other = open_file(ZVFS_O_RDONLY);
	expect_mmap_error(PAGE, RW, ZVFS_MAP_SHARED, other, 0, EACCES);
	p = map(PAGE, RW, ZVFS_MAP_PRIVATE, other, 0);
	zassert_ok(zvfs_munmap(p, PAGE));
	zassert_ok(zvfs_close(other));

	/* anonymous: zero-filled, writable, independent */
	p = map(2 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	q = map(PAGE, RW, ZVFS_MAP_SHARED | ZVFS_MAP_ANONYMOUS, -1, 0);
	for (size_t i = 0; i < 2 * PAGE; ++i) {
		zassert_equal(p[i], 0, "anonymous page not zero at %zu", i);
	}
	p[0] = 0x11;
	p[2 * PAGE - 1] = 0x22;
	q[0] = 0x33;
	zassert_equal(p[0], 0x11);
	zassert_equal(p[2 * PAGE - 1], 0x22);
	zassert_equal(q[0], 0x33);
	zassert_ok(zvfs_munmap(q, PAGE));
	zassert_ok(zvfs_munmap(p, 2 * PAGE));

	/* private file mapping: the file's contents, modifications stay private */
	p = map(FILE_SPAN, RW, ZVFS_MAP_PRIVATE, fd, 0);
	expect_mapped_file(p, 0, FILE_SIZE);
	for (size_t i = FILE_SIZE; i < FILE_SPAN; ++i) {
		zassert_equal(p[i], 0, "byte %zu past the end of the file is 0x%02x", i, p[i]);
	}
	p[0] = (uint8_t)~file_byte(0);
	zassert_ok(zvfs_msync(p, FILE_SPAN, ZVFS_MS_SYNC));
	expect_file_byte(fd, 0, file_byte(0));
	zassert_ok(zvfs_munmap(p, FILE_SPAN));
	expect_file_byte(fd, 0, file_byte(0));

	/* shared file mapping: modifications reach the file when synchronized */
	p = map(FILE_SPAN, RW, ZVFS_MAP_SHARED, fd, 0);
	expect_mapped_file(p, 0, FILE_SIZE);
	p[0] = (uint8_t)~file_byte(0);
	p[FILE_SIZE - 1] = (uint8_t)~file_byte(FILE_SIZE - 1);
	p[FILE_SIZE] = 0x5a;
	zassert_ok(zvfs_msync(p, FILE_SPAN, ZVFS_MS_SYNC));
	expect_file_byte(fd, 0, (uint8_t)~file_byte(0));
	expect_file_byte(fd, FILE_SIZE - 1, (uint8_t)~file_byte(FILE_SIZE - 1));
	expect_file_byte(fd, 1, file_byte(1));
	{
		struct zvfs_stat st;

		/* writes past the end of the file do not grow it */
		zassert_ok(zvfs_fstat(fd, &st));
		zassert_equal((size_t)st.size, FILE_SIZE);
	}
	p[0] = file_byte(0);
	p[FILE_SIZE - 1] = file_byte(FILE_SIZE - 1);
	zassert_ok(zvfs_munmap(p, FILE_SPAN));
	expect_file_byte(fd, 0, file_byte(0));

#ifdef CONFIG_ZVFS_PAGE_CACHE
	mmap_shared_pages(fd);
#endif
#if defined(CONFIG_ZVFS_PAGE_CACHE) && defined(CONFIG_FILE_SYSTEM_TMPFS)
	mmap_lent_pages();
#endif
#ifdef CONFIG_ZVFS_PAGE_CACHE_RETAIN
	if (!k_is_user_context()) {
		mmap_retained();
	}
#endif
#ifdef CONFIG_ZVFS_MMAP_FIXED
	mmap_fixed(fd);
#endif

	/* an offset */
	p = map(PAGE, ZVFS_PROT_READ, ZVFS_MAP_SHARED, fd, PAGE);
	expect_mapped_file(p, PAGE, PAGE);
	zassert_ok(zvfs_munmap(p, PAGE));

	/* the mapping keeps the file open after its descriptor is closed */
	other = open_file(ZVFS_O_RDWR);
	p = map(PAGE, RW, ZVFS_MAP_SHARED, other, 0);
	zassert_ok(zvfs_close(other));
	expect_mapped_file(p, 0, PAGE);
	p[2] = (uint8_t)~file_byte(2);
	zassert_ok(zvfs_msync(p, PAGE, ZVFS_MS_SYNC));
	zassert_ok(zvfs_munmap(p, PAGE));
	expect_file_byte(fd, 2, (uint8_t)~file_byte(2));
	write_file_byte(fd, 2, file_byte(2));

#ifdef CONFIG_MEM_BUS_FAULT_HOOK
	if (k_is_user_context()) {
		mmap_past_eof(fd);
	}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */

	zassert_ok(zvfs_close(fd));
}

/*
 * An object that owns its pages: mapped in place, so every mapping of it
 * aliases the same memory, and kept open by its mappings.
 */
struct page_obj {
	uint8_t mem[PAGE];
	int closed;
};

static struct page_obj pobj __aligned(PAGE);

static ssize_t pobj_read(void *obj, void *buf, size_t sz, size_t off)
{
	struct page_obj *o = obj;

	sz = (off >= sizeof(o->mem)) ? 0 : MIN(sz, sizeof(o->mem) - off);
	memcpy(buf, &o->mem[off], sz);

	return sz;
}

static ssize_t pobj_write(void *obj, const void *buf, size_t sz, size_t off)
{
	struct page_obj *o = obj;

	sz = (off >= sizeof(o->mem)) ? 0 : MIN(sz, sizeof(o->mem) - off);
	memcpy(&o->mem[off], buf, sz);

	return sz;
}

static int pobj_close(void *obj)
{
	((struct page_obj *)obj)->closed++;

	return 0;
}

static int pobj_ioctl(void *obj, unsigned int request, va_list args)
{
	struct page_obj *o = obj;

	switch (request) {
	case ZFD_IOCTL_MMAP: {
		size_t off = va_arg(args, size_t);
		size_t len = va_arg(args, size_t);
		void **addr = va_arg(args, void **);

		if ((off > sizeof(o->mem)) || (len > sizeof(o->mem) - off)) {
			errno = ENXIO;
			return -1;
		}
		*addr = &o->mem[off];
		return 0;
	}
	case ZFD_IOCTL_STAT: {
		struct zvfs_stat *st = va_arg(args, struct zvfs_stat *);

		*st = (struct zvfs_stat){.size = sizeof(o->mem), .mode = ZVFS_MODE_IFSHM};
		return 0;
	}
	default:
		errno = EOPNOTSUPP;
		return -1;
	}
}

static const struct fd_op_vtable pobj_vtable = {
	.read_offs = pobj_read,
	.write_offs = pobj_write,
	.close = pobj_close,
	.ioctl = pobj_ioctl,
};

ZTEST(zvfs_mmap, test_zvfs_mmap_object)
{
	int fd;
	uint8_t *p;
	uint8_t *q;

	memset(&pobj, 0, sizeof(pobj));
	fd = zvfs_reserve_fd();
	zassert_true(fd >= 0);
	zvfs_finalize_typed_fd(fd, &pobj, &pobj_vtable, ZVFS_MODE_IFSHM);

	/* out of the object's range */
	expect_mmap_error(PAGE, RW, ZVFS_MAP_SHARED, fd, PAGE, ENXIO);

	/* two mappings of the object alias its page */
	p = map(PAGE, RW, ZVFS_MAP_SHARED, fd, 0);
	q = map(PAGE, RW, ZVFS_MAP_SHARED, fd, 0);
	zassert_equal(p, pobj.mem, "not mapped in place");
	zassert_equal(q, pobj.mem, "not mapped in place");
	p[1] = 0x77;
	zassert_equal(q[1], 0x77);
	zassert_equal(pobj.mem[1], 0x77);

	/* the object stays open while mapped */
	zassert_ok(zvfs_close(fd));
	zassert_equal(pobj.closed, 0, "closed while mapped");

	/* both mappings share the address, so unmapping it releases both and closes the object */
	zassert_ok(zvfs_munmap(p, PAGE));
	zassert_equal(pobj.closed, 1, "not closed with the last mapping");
	zassert_ok(zvfs_munmap(q, PAGE));
	zassert_equal(pobj.closed, 1);
}

ZTEST_USER(zvfs_mmap, test_zvfs_munmap)
{
	int fd = open_file(ZVFS_O_RDWR);
	uint8_t *p;

	p = map(2 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);

	errno = 0;
	zassert_equal(zvfs_munmap(p, 0), -1);
	zassert_equal(errno, EINVAL);
	errno = 0;
	zassert_equal(zvfs_munmap(p + 1, PAGE), -1);
	zassert_equal(errno, EINVAL);

	if (!IS_ENABLED(CONFIG_MMU) && IS_ENABLED(CONFIG_USERSPACE)) {
		/* a memory-protection region covers a user mapping whole */
		errno = 0;
		zassert_equal(zvfs_munmap(p, PAGE), -1);
		zassert_equal(errno, EINVAL);
		zassert_ok(zvfs_munmap(p, 2 * PAGE));
	} else {
		/* unmapping the front of a mapping keeps the rest */
		p[PAGE] = 1;
		zassert_ok(zvfs_munmap(p, PAGE));
		zassert_equal(p[PAGE], 1);
		zassert_ok(zvfs_munmap(p + PAGE, PAGE));
		/* a range with no mapping in it is not an error */
		zassert_ok(zvfs_munmap(p, 2 * PAGE));

		/* unmapping the middle splits a mapping; the pieces are released on their own */
		p = map(3 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
		p[0] = 5;
		p[2 * PAGE] = 7;
		zassert_ok(zvfs_munmap(p + PAGE, PAGE));
		zassert_equal(p[0], 5);
		zassert_equal(p[2 * PAGE], 7);
		errno = 0;
		zassert_equal(zvfs_msync(p + PAGE, PAGE, ZVFS_MS_SYNC), -1);
		zassert_equal(errno, ENOMEM);
		zassert_ok(zvfs_munmap(p + 2 * PAGE, PAGE));
		zassert_equal(p[0], 5);
		zassert_ok(zvfs_munmap(p, PAGE));

		/* each piece of a shared file mapping writes its own range back */
		p = map(3 * PAGE, RW, ZVFS_MAP_SHARED, fd, 0);
		p[1] = (uint8_t)~file_byte(1);
		p[PAGE + 2] = (uint8_t)~file_byte(PAGE + 2);
		p[2 * PAGE + 3] = (uint8_t)~file_byte(2 * PAGE + 3);
		zassert_ok(zvfs_munmap(p + PAGE, PAGE));
		expect_file_byte(fd, PAGE + 2, (uint8_t)~file_byte(PAGE + 2));
		zassert_ok(zvfs_munmap(p + 2 * PAGE, PAGE));
		expect_file_byte(fd, 2 * PAGE + 3, (uint8_t)~file_byte(2 * PAGE + 3));
		zassert_ok(zvfs_munmap(p, PAGE));
		expect_file_byte(fd, 1, (uint8_t)~file_byte(1));
		write_file_byte(fd, 1, file_byte(1));
		write_file_byte(fd, PAGE + 2, file_byte(PAGE + 2));
		write_file_byte(fd, 2 * PAGE + 3, file_byte(2 * PAGE + 3));
	}

	/* unmapping a shared mapping writes its modifications back */
	p = map(PAGE, RW, ZVFS_MAP_SHARED, fd, 0);
	p[3] = (uint8_t)~file_byte(3);
	zassert_ok(zvfs_munmap(p, PAGE));
	expect_file_byte(fd, 3, (uint8_t)~file_byte(3));
	write_file_byte(fd, 3, file_byte(3));

	/* released mappings free their records */
	for (int i = 0; i < 2 * CONFIG_ZVFS_MMAP_MAX; ++i) {
		p = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
		p[0] = (uint8_t)i;
		zassert_ok(zvfs_munmap(p, PAGE));
	}

	zassert_ok(zvfs_close(fd));

	if (IS_ENABLED(CONFIG_MMU) || !IS_ENABLED(CONFIG_USERSPACE)) {
		/* a mapping split by a partial unmap goes, root and piece, in one call */
		p = map(3 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
		zassert_ok(zvfs_munmap(p + PAGE, PAGE));
		zassert_ok(zvfs_munmap(p, 3 * PAGE));
	}
}

ZTEST_USER(zvfs_mmap, test_zvfs_msync)
{
	int fd = open_file(ZVFS_O_RDWR);
	uint8_t *p;
	uint8_t b;

	p = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	errno = 0;
	zassert_equal(zvfs_msync(p, PAGE, 0x80), -1);
	zassert_equal(errno, EINVAL);
	errno = 0;
	zassert_equal(zvfs_msync(p, PAGE, ZVFS_MS_SYNC | ZVFS_MS_ASYNC), -1);
	zassert_equal(errno, EINVAL);
	errno = 0;
	zassert_equal(zvfs_msync(p + 1, PAGE, ZVFS_MS_SYNC), -1);
	zassert_equal(errno, EINVAL);
	zassert_ok(zvfs_msync(p, 0, ZVFS_MS_SYNC));
	zassert_ok(zvfs_munmap(p, PAGE));
	errno = 0;
	zassert_equal(zvfs_msync(p, PAGE, ZVFS_MS_SYNC), -1);
	zassert_equal(errno, ENOMEM);

	/* synchronous and asynchronous write-back of the requested range */
	p = map(2 * PAGE, RW, ZVFS_MAP_SHARED, fd, 0);
	p[PAGE + 7] = (uint8_t)~file_byte(PAGE + 7);
	zassert_ok(zvfs_msync(p + PAGE, PAGE, ZVFS_MS_SYNC));
	expect_file_byte(fd, PAGE + 7, (uint8_t)~file_byte(PAGE + 7));
	p[PAGE + 7] = file_byte(PAGE + 7);
	zassert_ok(zvfs_msync(p, 2 * PAGE, ZVFS_MS_ASYNC));
	expect_file_byte(fd, PAGE + 7, file_byte(PAGE + 7));

	if (IS_ENABLED(CONFIG_ZVFS_MMAP_DIRTY_TRACK)) {
		/* only the page modified through the mapping is written back */
		b = (uint8_t)~file_byte(PAGE + 3);
		write_file_byte(fd, PAGE + 3, b);
		p[5] = (uint8_t)~file_byte(5);
		zassert_ok(zvfs_msync(p, 2 * PAGE, ZVFS_MS_SYNC));
		expect_file_byte(fd, 5, (uint8_t)~file_byte(5));
		expect_file_byte(fd, PAGE + 3, b);

		/* a page written back is tracked again */
		p[5] = file_byte(5);
		p[PAGE + 9] = (uint8_t)~file_byte(PAGE + 9);
		zassert_ok(zvfs_msync(p, 2 * PAGE, ZVFS_MS_SYNC));
		expect_file_byte(fd, 5, file_byte(5));
		expect_file_byte(fd, PAGE + 9, (uint8_t)~file_byte(PAGE + 9));
		p[PAGE + 9] = file_byte(PAGE + 9);
		zassert_ok(zvfs_msync(p, 2 * PAGE, ZVFS_MS_SYNC));
		write_file_byte(fd, PAGE + 3, file_byte(PAGE + 3));
	}
	zassert_ok(zvfs_munmap(p, 2 * PAGE));

	/* invalidation re-reads the pages from the file */
	p = map(PAGE, ZVFS_PROT_READ, ZVFS_MAP_SHARED, fd, 0);
	zassert_equal(p[9], file_byte(9));
	b = (uint8_t)~file_byte(9);
	write_file_byte(fd, 9, b);
	zassert_ok(zvfs_msync(p, PAGE, ZVFS_MS_INVALIDATE));
	zassert_equal(p[9], b);
	zassert_ok(zvfs_msync(p, PAGE, ZVFS_MS_SYNC | ZVFS_MS_INVALIDATE));
	zassert_equal(p[8], file_byte(8));
	zassert_ok(zvfs_munmap(p, PAGE));
	write_file_byte(fd, 9, file_byte(9));

	/* a store through one mapping reaches the others, including one of a second open */
	{
		int fd2 = open_file(ZVFS_O_RDWR);
		uint8_t *q = map(PAGE, RW, ZVFS_MAP_SHARED, fd, 0);
		uint8_t *r = map(PAGE, RW, ZVFS_MAP_SHARED, fd2, 0);

		p = map(PAGE, RW, ZVFS_MAP_SHARED, fd, 0);
		p[11] = (uint8_t)~file_byte(11);
		zassert_ok(zvfs_msync(p, PAGE, ZVFS_MS_SYNC | ZVFS_MS_INVALIDATE));
		zassert_equal(q[11], (uint8_t)~file_byte(11));
		zassert_equal(r[11], (uint8_t)~file_byte(11));
		expect_file_byte(fd, 11, (uint8_t)~file_byte(11));
		p[11] = file_byte(11);
		zassert_ok(zvfs_msync(p, PAGE, ZVFS_MS_SYNC | ZVFS_MS_INVALIDATE));
		zassert_equal(r[11], file_byte(11));
		zassert_ok(zvfs_munmap(p, PAGE));
		zassert_ok(zvfs_munmap(q, PAGE));
		zassert_ok(zvfs_munmap(r, PAGE));
		zassert_ok(zvfs_close(fd2));
	}

	zassert_ok(zvfs_close(fd));
}

ZTEST_USER(zvfs_mmap, test_zvfs_mprotect)
{
	int fd = open_file(ZVFS_O_RDONLY);
	uint8_t *p;

	p = map(2 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	errno = 0;
	zassert_equal(zvfs_mprotect(p + 1, PAGE, ZVFS_PROT_READ), -1);
	zassert_equal(errno, EINVAL);
	errno = 0;
	zassert_equal(zvfs_mprotect(p, PAGE, 0x80), -1);
	zassert_equal(errno, EINVAL);
	errno = 0;
	zassert_equal(zvfs_mprotect(p, 2 * PAGE, ZVFS_PROT_WRITE | ZVFS_PROT_EXEC), -1);
	zassert_equal(errno, ENOTSUP);
	p[0] = 0x11;
	p[PAGE] = 0x33;
	if (!IS_ENABLED(CONFIG_MMU) && IS_ENABLED(CONFIG_USERSPACE)) {
		/* a memory-protection region covers a user mapping whole */
		errno = 0;
		zassert_equal(zvfs_mprotect(p, PAGE, ZVFS_PROT_READ), -1);
		zassert_equal(errno, EINVAL);
		p[0] = 0x22;
		zassert_equal(p[0], 0x22);
	} else {
		/* part of a mapping: that part alone changes, the rest keeps its access */
		zassert_ok(zvfs_mprotect(p, PAGE, ZVFS_PROT_READ));
		zassert_equal(p[0], 0x11);
		p[PAGE] = 0x44;
		zassert_equal(p[PAGE], 0x44);
		zassert_ok(zvfs_mprotect(p, PAGE, RW));
	}

	/* transitions */
	p[0] = 0x11;
	zassert_ok(zvfs_mprotect(p, 2 * PAGE, ZVFS_PROT_READ));
	zassert_equal(p[0], 0x11);
	zassert_ok(zvfs_mprotect(p, 2 * PAGE, ZVFS_PROT_NONE));
	zassert_ok(zvfs_mprotect(p, 2 * PAGE, RW));
	p[0] = 0x22;
	zassert_equal(p[0], 0x22);
	zassert_ok(zvfs_munmap(p, 2 * PAGE));

	errno = 0;
	zassert_equal(zvfs_mprotect(p, 2 * PAGE, ZVFS_PROT_READ), -1);
	zassert_equal(errno, ENOMEM);

	/* a shared mapping of a read-only file cannot become writable */
	p = map(PAGE, ZVFS_PROT_READ, ZVFS_MAP_SHARED, fd, 0);
	errno = 0;
	zassert_equal(zvfs_mprotect(p, PAGE, RW), -1);
	zassert_equal(errno, EACCES);
	zassert_ok(zvfs_munmap(p, PAGE));

	zassert_ok(zvfs_close(fd));
}

/* results of the mapper thread, checked by the test: a non-test thread must not assert */
static ZTEST_BMEM int mapper_mapped;
static ZTEST_BMEM int mapper_extra_ret;
static ZTEST_BMEM int mapper_extra_errno;
static ZTEST_BMEM void *mapper_addrs[CONFIG_ZVFS_MMAP_MAX];

static void mapper(void *p1, void *p2, void *p3)
{
	void *p = NULL;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* take every record, then exit without unmapping */
	mapper_mapped = 0;
	for (int i = 0; i < CONFIG_ZVFS_MMAP_MAX; ++i) {
		if (zvfs_mmap(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0, &p) != 0) {
			break;
		}
		((uint8_t *)p)[0] = (uint8_t)i;
		mapper_addrs[mapper_mapped++] = p;
	}
	errno = 0;
	mapper_extra_ret = zvfs_mmap(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0, &p);
	mapper_extra_errno = errno;
}

static K_THREAD_STACK_DEFINE(mapper_stack, 4096);
static struct k_thread mapper_thread;

/* the mappings of a thread are released when it exits; with processes they outlive it */
ZTEST(zvfs_mmap, test_zvfs_mmap_owner_exit)
{
	uint32_t opts = IS_ENABLED(CONFIG_USERSPACE) ? (K_USER | K_INHERIT_PERMS) : 0;
	uint8_t *p;
	int ret;

	k_thread_create(&mapper_thread, mapper_stack, K_THREAD_STACK_SIZEOF(mapper_stack), mapper,
			NULL, NULL, NULL, K_PRIO_PREEMPT(0), opts, K_NO_WAIT);
	ret = k_thread_join(&mapper_thread, K_SECONDS(5));
	zassert_ok(ret, "joining the mapping thread failed: %d", ret);
	/* the whole pool, less what a faulted test thread may have left to its process */
	zassert_true(mapper_mapped >= 1, "no mapping at all");
	zassert_equal(mapper_extra_ret, -1, "a mapping beyond the pool succeeded");
	zassert_equal(mapper_extra_errno, ENOMEM);

	if (IS_ENABLED(CONFIG_PROCESS)) {
		/* a member thread's mappings belong to the process: still there, still full */
		expect_mmap_error(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0, ENOMEM);
		for (int i = 0; i < mapper_mapped; ++i) {
			zassert_equal(((uint8_t *)mapper_addrs[i])[0], (uint8_t)i);
			zassert_ok(zvfs_munmap(mapper_addrs[i], PAGE));
		}
	}

	/* otherwise the next mapping operation releases them */
	p = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	zassert_equal(p[0], 0);
	zassert_ok(zvfs_munmap(p, PAGE));
}

#ifdef CONFIG_PROCESS
#define PROCESS_MARK 0xA5

static K_THREAD_STACK_DEFINE(child_stack, 4096);
static struct k_thread child_thread;

/* map the file, fill the pool with anonymous mappings, then leave without unmapping */
static void process_mapper(void *p1, void *p2, void *p3)
{
	int fd = (int)(intptr_t)p1;
	bool call_exit = p2 != NULL;
	void *p = NULL;
	int n = 0;

	ARG_UNUSED(p3);

	if (zvfs_mmap(PAGE, RW, ZVFS_MAP_SHARED, fd, 0, &p) == 0) {
		((uint8_t *)p)[0] = PROCESS_MARK;
		n++;
	}
	while (zvfs_mmap(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0, &p) == 0) {
		n++;
	}
	if (call_exit) {
		k_exit(n);
	}
	/* the leader returning ends the process as well */
}

static int spawn_mapper(int fd, bool call_exit)
{
	k_pid_t child = NULL;
	int wstatus = -1;
	struct sys_clone_args args = {
		.entry = process_mapper,
		.p1 = (void *)(intptr_t)fd,
		.p2 = call_exit ? &child : NULL,
		.thread = &child_thread,
		.stack = child_stack,
		.stack_size = K_THREAD_STACK_SIZEOF(child_stack),
		.prio = K_PRIO_PREEMPT(0),
	};

	int ret = sys_clone(&args, &child);

	zassert_ok(ret, "sys_clone failed: %d", ret);
	ret = k_waitpid(child, NULL, &wstatus, 0, K_FOREVER);
	zassert_ok(ret, "k_waitpid failed: %d", ret);
	zassert_true(K_WIFEXITED(wstatus), "wait status 0x%x", wstatus);

	return K_WEXITSTATUS(wstatus);
}

/* @a n mappings can be made: the ones a child made and left are gone */
static void expect_pool_free(int n)
{
	uint8_t *p[CONFIG_ZVFS_MMAP_MAX];

	zassert_true((n >= 1) && (n <= CONFIG_ZVFS_MMAP_MAX), "%d mappings", n);
	for (int i = 0; i < n; ++i) {
		p[i] = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	}
	for (int i = 0; i < n; ++i) {
		zassert_ok(zvfs_munmap(p[i], PAGE));
	}
}

/* the mappings of a process are released, written back, when it exits */
ZTEST(zvfs_mmap, test_zvfs_mmap_process_exit)
{
	int fd = zvfs_open(TFILE, ZVFS_O_RDWR, 0);
	int n;

	zassert_true(fd >= 0, "opening %s failed: %d", TFILE, errno);

	/* k_exit(): released in the child's own context, so the file is current at the reap */
	n = spawn_mapper(fd, true);
	expect_file_byte(fd, 0, PROCESS_MARK);
	expect_pool_free(n);

	/* the leader returning: released by the next mapping operation after the reap */
	write_file_byte(fd, 0, file_byte(0));
	zassert_equal(spawn_mapper(fd, false), 0);
	expect_file_byte(fd, 0, file_byte(0));
	expect_pool_free(n);
	expect_file_byte(fd, 0, PROCESS_MARK);

	zassert_ok(zvfs_close(fd));
}
#ifdef CONFIG_ZVFS_RLIMIT_AS
#define AS_INF ZVFS_RLIM_INFINITY

ZTEST_USER(zvfs_mmap, test_zvfs_getrlimit)
{
	struct zvfs_rlimit rl = {1, 1};
	size_t def = (CONFIG_ZVFS_RLIMIT_AS_DEFAULT == 0) ? AS_INF : CONFIG_ZVFS_RLIMIT_AS_DEFAULT;

	/* the build's default, soft equal to hard */
	zassert_ok(zvfs_getrlimit(ZVFS_RLIMIT_AS, &rl), "errno %d", errno);
	zassert_equal(rl.cur, def);
	zassert_equal(rl.max, def);
	errno = 0;
	zassert_equal(zvfs_getrlimit(ZVFS_RLIMIT_AS + 1, &rl), -1);
	zassert_equal(errno, EINVAL);
	if (!k_is_user_context()) {
		errno = 0;
		zassert_equal(zvfs_getrlimit(ZVFS_RLIMIT_AS, NULL), -1);
		zassert_equal(errno, EINVAL);
	}
}

/* a soft limit above the hard one, an unknown resource: refused and not in force */
static void setrlimit_invalid(void)
{
	struct zvfs_rlimit was, rl;

	zassert_ok(zvfs_getrlimit(ZVFS_RLIMIT_AS, &was));
	rl.cur = 2;
	rl.max = 1;
	errno = 0;
	zassert_equal(zvfs_setrlimit(ZVFS_RLIMIT_AS, &rl), -1);
	zassert_equal(errno, EINVAL);
	errno = 0;
	zassert_equal(zvfs_setrlimit(ZVFS_RLIMIT_AS + 1, &was), -1);
	zassert_equal(errno, EINVAL);
	if (!k_is_user_context()) {
		errno = 0;
		zassert_equal(zvfs_setrlimit(ZVFS_RLIMIT_AS, NULL), -1);
		zassert_equal(errno, EINVAL);
	}
	zassert_ok(zvfs_getrlimit(ZVFS_RLIMIT_AS, &rl));
	zassert_equal(rl.cur, was.cur);
	zassert_equal(rl.max, was.max);
}

/* the soft limit bounds the bytes the caller maps, in force at once */
static void setrlimit_bound(void)
{
	struct zvfs_rlimit was, rl, got;
	void *p = NULL;
	void *q = NULL;

	zassert_ok(zvfs_getrlimit(ZVFS_RLIMIT_AS, &was));
	rl = was;
	rl.cur = 2 * PAGE;
	zassert_ok(zvfs_setrlimit(ZVFS_RLIMIT_AS, &rl), "errno %d", errno);
	zassert_ok(zvfs_getrlimit(ZVFS_RLIMIT_AS, &got));
	zassert_equal(got.cur, 2 * PAGE);
	zassert_equal(got.max, was.max);
	p = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	/* the mapping that would cross the limit fails whole */
	errno = 0;
	zassert_equal(zvfs_mmap(2 * PAGE, RW, ZVFS_MAP_SHARED | ZVFS_MAP_ANONYMOUS, -1, 0, &q), -1);
	zassert_equal(errno, ENOMEM);
	q = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	/* releasing one makes room again */
	zassert_ok(zvfs_munmap(p, PAGE));
	p = map(PAGE, RW, ZVFS_MAP_SHARED | ZVFS_MAP_ANONYMOUS, -1, 0);
	zassert_ok(zvfs_munmap(p, PAGE));
	zassert_ok(zvfs_munmap(q, PAGE));
	/* the limit is on bytes, not mappings: one that fits exactly */
	p = map(2 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	zassert_ok(zvfs_munmap(p, 2 * PAGE));
	zassert_ok(zvfs_setrlimit(ZVFS_RLIMIT_AS, &was));
}

#ifdef CONFIG_SYS_PROCESS
static void rlimit_child(void *p1, void *p2, void *p3)
{
	struct zvfs_rlimit rl;
	struct zvfs_rlimit low = {.cur = 2 * PAGE, .max = 2 * PAGE};
	void *p = NULL;
	int seen = 0;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	/* the parent's limits at the clone */
	seen += (zvfs_getrlimit(ZVFS_RLIMIT_AS, &rl) == 0) && (rl.cur == 4 * PAGE) &&
		(rl.max == AS_INF);
	/* lowering the hard limit is the process's to do ... */
	seen += (zvfs_setrlimit(ZVFS_RLIMIT_AS, &low) == 0);
	/* ... and final: no privilege raises it again */
	low.cur = 3 * PAGE;
	low.max = 3 * PAGE;
	seen += (zvfs_setrlimit(ZVFS_RLIMIT_AS, &low) == -1) && (errno == EPERM);
	seen += (zvfs_mmap(3 * PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0, &p) == -1) &&
		(errno == ENOMEM);
	k_exit(seen);
}

/* the limits are each process's own: the parent's at the clone, lowered for itself alone */
static void setrlimit_process(void)
{
	struct zvfs_rlimit was, rl;
	k_pid_t child = NULL;
	int wstatus = -1;
	struct sys_clone_args args = {
		.entry = rlimit_child,
		.thread = &child_thread,
		.stack = child_stack,
		.stack_size = K_THREAD_STACK_SIZEOF(child_stack),
		.prio = K_PRIO_PREEMPT(0),
	};
	int ret;

	zassert_ok(zvfs_getrlimit(ZVFS_RLIMIT_AS, &was));
	zassert_equal(was.max, AS_INF, "the scenario's default");
	rl = was;
	rl.cur = 4 * PAGE;
	zassert_ok(zvfs_setrlimit(ZVFS_RLIMIT_AS, &rl));
	ret = sys_clone(&args, &child);
	zassert_ok(ret, "sys_clone failed: %d", ret);
	ret = k_waitpid(child, NULL, &wstatus, 0, K_FOREVER);
	zassert_ok(ret, "k_waitpid failed: %d", ret);
	zassert_true(K_WIFEXITED(wstatus), "wait status 0x%x", wstatus);
	zassert_equal(K_WEXITSTATUS(wstatus), 4, "the child saw %d of 4", K_WEXITSTATUS(wstatus));
	/* the child's hard limit was the child's */
	zassert_ok(zvfs_getrlimit(ZVFS_RLIMIT_AS, &rl));
	zassert_equal(rl.cur, 4 * PAGE);
	zassert_equal(rl.max, was.max);
	zassert_ok(zvfs_setrlimit(ZVFS_RLIMIT_AS, &was));
}
#endif /* CONFIG_SYS_PROCESS */

ZTEST_USER(zvfs_mmap, test_zvfs_setrlimit)
{
	setrlimit_invalid();
	setrlimit_bound();
#ifdef CONFIG_SYS_PROCESS
	if (!k_is_user_context()) {
		setrlimit_process();
	}
#endif /* CONFIG_SYS_PROCESS */
}
#endif /* CONFIG_ZVFS_RLIMIT_AS */

#endif /* CONFIG_PROCESS */

#ifdef CONFIG_PROCESS_VM
#define OWN_SIZE (2 * 1024 * 1024 + PAGE)

static void fork_child(void *p1, void *p2, void *p3)
{
	uint8_t *shared = p1;
	uint8_t *priv = p2;
	uint8_t *file = p3;
	void *own = NULL;
	int seen = 0;

	/* the parent's values, through the copied address space */
	seen += (shared[0] == 1);
	seen += (priv[0] == 2);
	seen += (file[0] == file_byte(0));
	shared[0] = 0x11;
	priv[0] = 0x22;
	file[0] = 0x33;
	/* the copy of the private page is the child's to release ... */
	seen += (zvfs_munmap(priv, PAGE) == 0);
	/*
	 * ... as is a mapping made after the fork, all the way to its release; wide enough
	 * to reach a region of the address space the fork never touched
	 */
	if (zvfs_mmap(OWN_SIZE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0, &own) == 0) {
		seen++;
		((uint8_t *)own)[0] = 0x44;
		((uint8_t *)own)[OWN_SIZE - 1] = 0x44;
		seen += (zvfs_munmap(own, OWN_SIZE) == 0);
	}
	k_exit(seen);
}

static void exhausted_child(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_exit(0);
}

/*
 * A fork that runs out of page tables fails with -ENOMEM; the parent and the children
 * that did fork carry on. (A pooled child domain keeps its base tables once initialized,
 * so the budget a later fork sees depends on how many pool slots have been used.)
 */
static void fork_until_enomem(void)
{
	k_pid_t children[16];
	int n = 0;
	int ret = 0;
	struct sys_clone_args args = {
		.flags = SYS_CLONE_VM_COPY | SYS_CLONE_PAUSED,
		.entry = exhausted_child,
		.stack_size = 4096,
		.prio = k_thread_priority_get(k_current_get()),
		.options = K_USER,
	};

	while (n < ARRAY_SIZE(children)) {
		ret = sys_clone(&args, &children[n]);
		if (ret != 0) {
			break;
		}
		n++;
	}
	zassert_true(n > 0, "sys_clone failed: %d", ret);
	zassert_true((ret == 0) || (ret == -ENOMEM), "sys_clone failed: %d", ret);
	for (int i = 0; i < n; i++) {
		int wstatus = -1;

		k_thread_start(children[i]);
		zassert_ok(k_waitpid(children[i], NULL, &wstatus, 0, K_FOREVER));
		zassert_true(K_WIFEXITED(wstatus) && (K_WEXITSTATUS(wstatus) == 0), "0x%x",
			     wstatus);
	}
}

#ifdef CONFIG_ZVFS_PAGE_CACHE
static void fork_cow_child(void *p1, void *p2, void *p3)
{
	uint8_t *priv = p1;
	int seen = 0;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* the file's page, whatever the parent wrote there after the fork */
	seen |= (priv[0] == file_byte(0)) ? BIT(0) : 0;
	/* the copy the parent took before the fork */
	seen |= (priv[PAGE] == 0x42) ? BIT(1) : 0;
	/* the child's own copy */
	priv[0] = 0x99;
	seen |= (priv[0] == 0x99) ? BIT(2) : 0;
	k_exit(seen);
}

/* the pages of a private file mapping are shared with the child until either side writes */
static void fork_cow(int fd)
{
	k_pid_t child = NULL;
	int wstatus = -1;
	uint8_t *priv;
	struct sys_clone_args args = {
		.flags = SYS_CLONE_VM_COPY,
		.entry = fork_cow_child,
		.stack_size = 4096,
		.prio = k_thread_priority_get(k_current_get()),
		.options = K_USER,
	};

	/* the file as the fixture wrote it: an earlier section stored through a shared mapping */
	write_file_byte(fd, 0, file_byte(0));
	priv = map(2 * PAGE, RW, ZVFS_MAP_PRIVATE, fd, 0);
	args.p1 = priv;
	priv[PAGE] = 0x42;
	zassert_ok(sys_clone(&args, &child));
	/* after the fork: the parent's copy, not the child's page */
	priv[0] = 0x24;
	zassert_ok(k_waitpid(child, NULL, &wstatus, 0, K_FOREVER));
	zassert_true(K_WIFEXITED(wstatus), "wait status 0x%x", wstatus);
	zassert_equal(K_WEXITSTATUS(wstatus), 0x7,
		      "the child saw %#x of 0x7 (file page, parent's copy, own copy)",
		      K_WEXITSTATUS(wstatus));
	zassert_equal(priv[0], 0x24, "the child's write reached the parent");
	zassert_equal(priv[PAGE], 0x42);
	zassert_ok(zvfs_munmap(priv, 2 * PAGE));
	expect_file_byte(fd, 0, file_byte(0));
}
#endif /* CONFIG_ZVFS_PAGE_CACHE */

/* a process cloned with its address space inherits the mappings */
ZTEST_USER(zvfs_mmap, test_zvfs_mmap_fork)
{
	int fd = zvfs_open(TFILE, ZVFS_O_RDWR, 0);
	k_pid_t child = NULL;
	int wstatus = -1;
	int ret;
	uint8_t *shared, *priv, *file;
	struct sys_clone_args args = {
		.flags = SYS_CLONE_VM_COPY,
		.entry = fork_child,
		.stack_size = 4096,
		.prio = k_thread_priority_get(k_current_get()),
		.options = K_USER,
	};

	zassert_true(fd >= 0, "opening %s failed: %d", TFILE, errno);
	shared = map(PAGE, RW, ZVFS_MAP_SHARED | ZVFS_MAP_ANONYMOUS, -1, 0);
	priv = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	file = map(PAGE, RW, ZVFS_MAP_SHARED, fd, 0);
	shared[0] = 1;
	priv[0] = 2;
	args.p1 = shared;
	args.p2 = priv;
	args.p3 = file;

	ret = sys_clone(&args, &child);
	zassert_ok(ret, "sys_clone failed: %d", ret);
	ret = k_waitpid(child, NULL, &wstatus, 0, K_FOREVER);
	zassert_ok(ret, "k_waitpid failed: %d", ret);
	zassert_true(K_WIFEXITED(wstatus), "wait status 0x%x", wstatus);
	zassert_equal(K_WEXITSTATUS(wstatus), 6, "the child saw %d of 3 mappings and its own",
		      K_WEXITSTATUS(wstatus));

	/* shared pages are the same pages in both; the private page was copied */
	zassert_equal(shared[0], 0x11);
	zassert_equal(priv[0], 2);
	zassert_equal(file[0], 0x33);
	zassert_ok(zvfs_msync(file, PAGE, ZVFS_MS_SYNC));
	expect_file_byte(fd, 0, 0x33);

	zassert_ok(zvfs_munmap(shared, PAGE));
	zassert_ok(zvfs_munmap(priv, PAGE));
	zassert_ok(zvfs_munmap(file, PAGE));
	/* the child's copies went with the child */
	expect_pool_free(3);
#ifdef CONFIG_ZVFS_PAGE_CACHE
	fork_cow(fd);
#endif
	zassert_ok(zvfs_close(fd));

	fork_until_enomem();
}
#endif /* CONFIG_PROCESS_VM */

/* without demand paging every page is resident already: locking succeeds without effect */
static void expect_mlock(int ret)
{
	zassert_ok(ret, "errno %d", errno);
}

ZTEST_USER(zvfs_mmap, test_zvfs_mlock)
{
	uint8_t *p, *q;

	errno = 0;
	zassert_equal(zvfs_mlock(NULL, 0, BIT(2)), -1);
	zassert_equal(errno, EINVAL);
	zassert_equal(zvfs_mlock(&p, 0, ZVFS_MLOCK_CURRENT), -1);
	zassert_equal(errno, EINVAL);
	zassert_equal(zvfs_mlock(NULL, 1, ZVFS_MLOCK_FUTURE), -1);
	zassert_equal(errno, EINVAL);
	zassert_equal(zvfs_mlock((void *)UINTPTR_MAX, 2, 0), -1);
	zassert_equal(errno, EINVAL);
	if (k_is_user_context()) {
		/* memory the caller cannot read is not its to lock */
		zassert_equal(zvfs_mlock(&fs_mnt, sizeof(fs_mnt), 0), -1);
		zassert_equal(errno, ENOMEM);
	}

	p = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	p[0] = 1;
	expect_mlock(zvfs_mlock(p, 0, 0));
	expect_mlock(zvfs_mlock(p, PAGE, 0));
	zassert_equal(p[0], 1);

	/* every mapping from now on is locked at creation */
	expect_mlock(zvfs_mlock(NULL, 0, ZVFS_MLOCK_CURRENT | ZVFS_MLOCK_FUTURE));
	q = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	q[0] = 2;
	expect_mlock(zvfs_munlock(NULL, 0, ZVFS_MLOCK_FUTURE));
	expect_mlock(zvfs_munlock(NULL, 0, ZVFS_MLOCK_CURRENT));
	zassert_equal(p[0], 1);
	zassert_equal(q[0], 2);

	zassert_ok(zvfs_munmap(p, PAGE));
	zassert_ok(zvfs_munmap(q, PAGE));
}

ZTEST_USER(zvfs_mmap, test_zvfs_munlock)
{
	uint8_t *p;

	errno = 0;
	zassert_equal(zvfs_munlock(NULL, 0, BIT(2)), -1);
	zassert_equal(errno, EINVAL);
	zassert_equal(zvfs_munlock(&p, 0, ZVFS_MLOCK_CURRENT), -1);
	zassert_equal(errno, EINVAL);
	zassert_equal(zvfs_munlock((void *)UINTPTR_MAX, 2, 0), -1);
	zassert_equal(errno, EINVAL);

	/* a mapping's pages stay resident: unlocking them is accepted and changes nothing */
	p = map(PAGE, RW, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	p[0] = 3;
	expect_mlock(zvfs_munlock(p, 0, 0));
	expect_mlock(zvfs_munlock(p, PAGE, 0));
	zassert_equal(p[0], 3);
	zassert_ok(zvfs_munmap(p, PAGE));
}

/* the faulting test cannot unmap: with processes its mapping outlives the aborted thread */
static ZTEST_BMEM void *fault_leftover;

/* a write through a read-only mapping faults */
ZTEST_USER(zvfs_mmap, test_zvfs_mmap_fault)
{
	volatile uint8_t *p;

	if (!IS_ENABLED(CONFIG_MMU) && !IS_ENABLED(CONFIG_USERSPACE)) {
		ztest_test_skip();
	}

	p = map(PAGE, ZVFS_PROT_READ, ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS, -1, 0);
	fault_leftover = (void *)p;
	zassert_equal(p[0], 0);

	ztest_set_fault_valid(true);
	p[0] = 1;
	ztest_test_fail();
}

static void file_reset(void)
{
	uint8_t buf[64];
	int fd;

	(void)zvfs_unlink(TFILE);
	fd = zvfs_open(TFILE, ZVFS_O_WRONLY | ZVFS_O_CREAT | ZVFS_O_TRUNC, 0600);
	zassert_true(fd >= 0, "creating %s failed: %d", TFILE, errno);
	for (size_t pos = 0; pos < FILE_SIZE; pos += sizeof(buf)) {
		size_t n = MIN(sizeof(buf), FILE_SIZE - pos);

		for (size_t i = 0; i < n; ++i) {
			buf[i] = file_byte(pos + i);
		}
		zassert_equal(zvfs_write(fd, buf, n), (ssize_t)n);
	}
	zassert_ok(zvfs_close(fd));
}

static void *suite_setup(void)
{
	zassert_ok(fs_mount(&fs_mnt));
#ifdef CONFIG_FILE_SYSTEM_TMPFS
	zassert_ok(fs_mount(&tmp_mnt));
#endif

	return NULL;
}

/* in the test thread: with processes, only a member of the tests' process can unmap */
static void suite_before(void *arg)
{
	ARG_UNUSED(arg);
	if (fault_leftover != NULL) {
		(void)zvfs_munmap(fault_leftover, PAGE);
		fault_leftover = NULL;
	}
	file_reset();
}

static void suite_teardown(void *arg)
{
	ARG_UNUSED(arg);
	(void)zvfs_unlink(TFILE);
	(void)fs_unmount(&fs_mnt);
#ifdef CONFIG_FILE_SYSTEM_TMPFS
	(void)fs_unmount(&tmp_mnt);
#endif
}

#ifdef CONFIG_ZVFS_MMAP_PLACED
/* mappings the kernel places inside a range of its own, for a process, and writes itself */
ZTEST(zvfs_mmap, test_z_zvfs_mmap_placed)
{
	struct k_process *self = k_current_get()->process;
	const uint8_t data[4] = {0x11, 0x22, 0x33, 0x44};
	size_t free_before = k_mem_free_get();
	int fd = open_file(ZVFS_O_RDONLY);
	uint8_t *span = z_mem_virt_reserve(3 * PAGE);
	size_t free_mapped;

	zassert_not_null(span);

	/* a page-aligned range of a descriptor of the caller, at a page-aligned address */
	zassert_equal(z_zvfs_mmap_placed(self, NULL, fd, 0, PAGE, ZVFS_PROT_READ, span + 1),
		      -EINVAL);
	zassert_equal(z_zvfs_mmap_placed(self, NULL, fd, 1, PAGE, ZVFS_PROT_READ, span), -EINVAL);
	zassert_equal(z_zvfs_mmap_placed(self, NULL, fd, 0, 0, ZVFS_PROT_READ, span), -EINVAL);
	zassert_equal(z_zvfs_mmap_placed(self, NULL, fd, 0, PAGE, RW | ZVFS_PROT_EXEC, span),
		      -ENOTSUP);
	zassert_equal(z_zvfs_mmap_placed(self, NULL, CONFIG_ZVFS_OPEN_MAX, 0, PAGE, ZVFS_PROT_READ,
					 span),
		      -EBADF);
	/* nothing placed yet */
	zassert_equal(z_zvfs_mmap_write(self, span, data, 1), -EFAULT);
	zassert_equal(z_zvfs_mprotect_placed(self, span, PAGE, ZVFS_PROT_READ), -EFAULT);
	zassert_equal(k_mem_free_get(), free_before);

	/* page 0 of the file read-only, page 1 private and writable, a page of zeros last */
	zassert_ok(z_zvfs_mmap_placed(self, NULL, fd, 0, PAGE, ZVFS_PROT_READ, span));
	zassert_ok(z_zvfs_mmap_placed(self, NULL, fd, PAGE, PAGE, RW, span + PAGE));
	zassert_ok(z_zvfs_mmap_placed(self, NULL, -1, 0, PAGE, RW, span + 2 * PAGE));
	free_mapped = k_mem_free_get();
	zassert_true(free_before - free_mapped >= 2 * PAGE, "%zu bytes for two file pages",
		     free_before - free_mapped);
	expect_mapped_file(span, 0, 2 * PAGE);
	zassert_equal(span[2 * PAGE], 0);
	zassert_equal(span[3 * PAGE - 1], 0);

	/* a write copies the page it lands on, that page alone, and leaves the file as it was */
	zassert_ok(z_zvfs_mmap_write(self, span + PAGE + 10, data, sizeof(data)));
	zassert_equal(k_mem_free_get(), free_mapped - PAGE, "the copy took %zu bytes",
		      free_mapped - k_mem_free_get());
	zassert_equal(span[PAGE + 9], file_byte(PAGE + 9));
	zassert_equal(span[PAGE + 10], 0x11);
	zassert_equal(span[PAGE + 13], 0x44);
	zassert_equal(span[PAGE + 14], file_byte(PAGE + 14));
	expect_file_byte(fd, PAGE + 10, file_byte(PAGE + 10));
	/* a second write to the page needs no second copy */
	zassert_ok(z_zvfs_mmap_write(self, span + PAGE, data, 2));
	zassert_equal(span[PAGE], 0x11);
	zassert_equal(k_mem_free_get(), free_mapped - PAGE);
	/* zeros into the page of zeros: the page is copied, then cleared */
	zassert_ok(z_zvfs_mmap_write(self, span + 2 * PAGE + 8, NULL, 8));
	zassert_equal(k_mem_free_get(), free_mapped - 2 * PAGE);
	zassert_ok(z_zvfs_mmap_write(self, span + 2 * PAGE + 8, data, 4));
	zassert_equal(span[2 * PAGE + 7], 0);
	zassert_equal(span[2 * PAGE + 9], 0x22);
	zassert_equal(span[2 * PAGE + 12], 0);
	/* a write stays within one mapping */
	zassert_equal(z_zvfs_mmap_write(self, span + 2 * PAGE - 2, data, 4), -EFAULT);
	zassert_equal(z_zvfs_mmap_write(self, span + 3 * PAGE - 2, data, 4), -EFAULT);
	/* the read-only page is written like any other: the loader decides, not the protection */
	zassert_ok(z_zvfs_mmap_write(self, span + 2, data, 1));
	zassert_equal(span[2], 0x11);
	zassert_equal(k_mem_free_get(), free_mapped - 3 * PAGE);

	/* protection changes apply to mappings wholly inside the range */
	zassert_ok(z_zvfs_mprotect_placed(self, span + PAGE, PAGE, ZVFS_PROT_READ));
	zassert_equal(span[PAGE + 10], 0x11);
	zassert_equal(z_zvfs_mprotect_placed(self, span + PAGE + 1, PAGE, ZVFS_PROT_READ), -EINVAL);
	zassert_equal(z_zvfs_mprotect_placed(self, span + 3 * PAGE, PAGE, ZVFS_PROT_READ), -EFAULT);
	zassert_ok(z_zvfs_mprotect_placed(self, span, 3 * PAGE, RW));

	/* release: the frames go back, the range stays the caller's */
	z_zvfs_munmap_placed(self, span, 2 * PAGE);
	zassert_equal(span[2 * PAGE + 9], 0x22, "the mapping outside the range went too");
	z_zvfs_munmap_placed(self, span + 2 * PAGE, PAGE);
	/* everything back but the file's two pages, when those are kept */
	zassert_equal(k_mem_free_get(),
		      IS_ENABLED(CONFIG_ZVFS_PAGE_CACHE_RETAIN) ? free_mapped : free_before,
		      "%zu bytes not given back", free_before - k_mem_free_get());
	z_mem_virt_release(span, 3 * PAGE);
	zassert_ok(zvfs_close(fd));
}
#endif /* CONFIG_ZVFS_MMAP_PLACED */

ZTEST_SUITE(zvfs_mmap, NULL, suite_setup, suite_before, NULL, suite_teardown);
