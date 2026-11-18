/*
 * Copyright (c) 2020 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/types.h>
#include <stdbool.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/settings/settings.h>

#include <zephyr/storage/stream_flash.h>

#define BUF_LEN 512
#define MAX_PAGE_SIZE 0x1000 /* Max supported page size to run test on */
#define MAX_NUM_PAGES 4      /* Max number of pages used in these tests */
#define TESTBUF_SIZE (MAX_PAGE_SIZE * MAX_NUM_PAGES)
#define SOC_NV_FLASH_NODE DT_INST(0, soc_nv_flash)
#define FLASH_SIZE DT_REG_SIZE(SOC_NV_FLASH_NODE)

/* so that we don't overwrite the application when running on hw */
#define FLASH_BASE (128*1024)
#define FLASH_AVAILABLE (FLASH_SIZE-FLASH_BASE)

static const struct device *const fdev = DEVICE_DT_GET(DT_CHOSEN(zephyr_flash_controller));
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static const struct flash_driver_api *api;
static const struct flash_pages_layout *layout;
static size_t layout_size;
#endif
static struct stream_flash_ctx ctx;
#if defined(CONFIG_FLASH_PAGE_LAYOUT) && defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE)
static struct stream_flash_ctx ctx1;
#endif
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static int page_size;
#endif
static uint8_t *cb_buf;
static size_t cb_len;
static size_t cb_offset;
static int cb_ret;

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static const char progress_key[] = "sf-test/progress";
#endif

static uint8_t generic_buf[BUF_LEN];
#if defined(CONFIG_FLASH_PAGE_LAYOUT) && defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE)
static uint8_t generic_buf1[BUF_LEN];
#endif
static uint8_t read_buf[TESTBUF_SIZE];
const static uint8_t write_buf[TESTBUF_SIZE] = {[0 ... TESTBUF_SIZE - 1] = 0xaa};
static uint8_t written_pattern[TESTBUF_SIZE] = {[0 ... TESTBUF_SIZE - 1] = 0xaa};
#if defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE)
static uint8_t erased_pattern[TESTBUF_SIZE]  = {[0 ... TESTBUF_SIZE - 1] = 0xff};
#endif
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static uint32_t erase_count;
#endif

#define VERIFY_BUF(start, size, buf) \
do { \
	rc = flash_read(fdev, FLASH_BASE + start, read_buf, size); \
	zassert_equal(rc, 0, "should succeed"); \
	zassert_mem_equal(read_buf, buf, size, "should equal %s", #buf);\
} while (0)

#define VERIFY_WRITTEN(start, size) VERIFY_BUF(start, size, written_pattern)
#if defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE)
#define VERIFY_ERASED(start, size) VERIFY_BUF(start, size, erased_pattern)
#else
#define VERIFY_ERASED(start, size)
#endif

int stream_flash_callback(uint8_t *buf, size_t len, size_t offset)
{
	if (cb_buf) {
		zassert_equal(cb_buf, buf, "incorrect buf");
		zassert_equal(cb_len, len, "incorrect length");
		zassert_equal(cb_offset, offset, "incorrect offset");
	}

	return cb_ret;
}

#ifdef CONFIG_FLASH_PAGE_LAYOUT
static void erase_flash(void)
{
#if defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE)
	int rc;
#if defined(CONFIG_FLASH_HAS_NO_EXPLICIT_ERASE)
	const struct flash_parameters *fparam = flash_get_parameters(fdev);

	if (!(flash_params_get_erase_cap(fparam) & FLASH_ERASE_C_EXPLICIT)) {
		return;
	}
#endif

	for (int i = 0; i < MAX_NUM_PAGES; i++) {
		rc = flash_erase(fdev,
				 FLASH_BASE + (i * layout->pages_size),
				 layout->pages_size);
		zassert_equal(rc, 0, "should succeed");
	}
#endif
}
#endif

static void init_target(void)
{
	int rc;

	/* Ensure that target is clean */
	memset(&ctx, 0, sizeof(ctx));
	memset(generic_buf, 0, BUF_LEN);

	/* Disable callback tests */
	cb_len = 0;
	cb_offset = 0;
	cb_buf = NULL;
	cb_ret = 0;

#ifdef CONFIG_FLASH_PAGE_LAYOUT
	erase_flash();
#endif

	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, false,
			       stream_flash_callback);
	zassert_equal(rc, 0, "expected success");
}

ZTEST(lib_stream_flash, test_stream_flash_init)
{
	int rc;

	init_target();

#ifdef CONFIG_FLASH_PAGE_LAYOUT
	/* End address out of range */
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE + 4,
			       false, NULL);
	zassert_true(rc < 0, "should fail as size is more than available");

	/* End address overflows `size_t` */
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, SIZE_MAX, false, NULL);
	zassert_equal(rc, -EFAULT, "should fail as offset + size overflows");

	rc = stream_flash_init(NULL, fdev, generic_buf, BUF_LEN, FLASH_BASE, 0, false, NULL);
	zassert_true(rc < 0, "should fail as ctx is NULL");

	rc = stream_flash_init(&ctx, NULL, generic_buf, BUF_LEN, FLASH_BASE, 0, false, NULL);
	zassert_true(rc < 0, "should fail as fdev is NULL");

	rc = stream_flash_init(&ctx, fdev, NULL, BUF_LEN, FLASH_BASE, 0, false, NULL);
	zassert_true(rc < 0, "should fail as buffer is NULL");

	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, 0, false, NULL);
	zassert_equal(rc, -EFAULT, "should fail as size 0");

	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN,
			       flash_get_write_block_size(ctx.fdev) - 1, 0, false, NULL);
	zassert_equal(rc, -EFAULT, "should fail as size is not aligned to write block size ");
	flash_get_write_block_size(ctx.fdev);
#endif

#ifndef CONFIG_FLASH_PAGE_LAYOUT
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, true,
			       stream_flash_callback);
	zassert_equal(rc, -ENOTSUP, "should fail as auto_erase requires page layout");
#endif


#ifndef CONFIG_FLASH_HAS_EXPLICIT_ERASE
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, true,
			       stream_flash_callback);
	zassert_equal(rc, -ENOTSUP, "should fail as auto_erase requires explicit erase");
#endif
}

ZTEST(lib_stream_flash, test_stream_flash_buffered_write)
{
	int rc;

	init_target();

	/* Don't fill up the buffer */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN - 1, false);
	zassert_equal(rc, 0, "expected success");

	/* Verify that no data has been written */
	VERIFY_ERASED(0, BUF_LEN);

	/* Now, write the missing byte, which should trigger a dump to flash */
	rc = stream_flash_buffered_write(&ctx, write_buf, 1, false);
	zassert_equal(rc, 0, "expected success");

	VERIFY_WRITTEN(0, BUF_LEN);
}

#ifdef CONFIG_FLASH_PAGE_LAYOUT
ZTEST(lib_stream_flash, test_stream_flash_buffered_write_cross_buf_border)
{
	int rc;

	init_target();

	/* Test when write crosses border of the buffer */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN + 128, false);
	zassert_equal(rc, 0, "expected success");

	/* 1xBuffer should be dumped to flash */
	VERIFY_WRITTEN(0, BUF_LEN);

	/* Fill rest of the buffer */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN - 128, false);
	zassert_equal(rc, 0, "expected success");
	VERIFY_WRITTEN(BUF_LEN, BUF_LEN);

	/* Fill half of the buffer */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN/2, false);
	zassert_equal(rc, 0, "expected success");

	/* Flush the buffer */
	rc = stream_flash_buffered_write(&ctx, write_buf, 0, true);
	zassert_equal(rc, 0, "expected success");

	/* Two and a half buffers should be written */
	VERIFY_WRITTEN(0, BUF_LEN * 2 + BUF_LEN / 2);
}
#endif

ZTEST(lib_stream_flash, test_stream_flash_buffered_write_unaligned)
{
	int rc;

	if (flash_get_write_block_size(fdev) == 1) {
		ztest_test_skip();
	}

	init_target();

	/* Test unaligned data size */
	rc = stream_flash_buffered_write(&ctx, write_buf, 1, true);
	zassert_equal(rc, 0, "expected success (%d)", rc);

	/* 1 byte should be dumped to flash */
	VERIFY_WRITTEN(0, 1);

	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE + BUF_LEN,
			       FLASH_AVAILABLE - BUF_LEN, false, stream_flash_callback);
	zassert_equal(rc, 0, "expected success");

	/* Trigger verification in callback */
	cb_buf = generic_buf;
	cb_len = BUF_LEN - 1;
	cb_offset = FLASH_BASE + BUF_LEN;

	/* Test unaligned data size */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN - 1, true);
	zassert_equal(rc, 0, "expected success");

	/* BUF_LEN-1 bytes should be dumped to flash */
	VERIFY_WRITTEN(BUF_LEN, BUF_LEN - 1);
}

#ifdef CONFIG_FLASH_PAGE_LAYOUT
ZTEST(lib_stream_flash, test_stream_flash_buffered_write_multi_page)
{
	int rc;
	int num_pages = MAX_NUM_PAGES - 1;

	init_target();

	/* Test when write spans multiple pages crosses border of page */
	rc = stream_flash_buffered_write(&ctx, write_buf,
					 (page_size * num_pages) + 128, false);
	zassert_equal(rc, 0, "expected success");

	/* First three pages should be written */
	VERIFY_WRITTEN(0, page_size * num_pages);

	/* Fill rest of the page */
	rc = stream_flash_buffered_write(&ctx, write_buf,
					 page_size - 128, false);
	zassert_equal(rc, 0, "expected success");

	/* First four pages should be written */
	VERIFY_WRITTEN(0, BUF_LEN * (num_pages + 1));
}
#endif

/* Stream across several pages starting page_offset bytes into a page, then read the
 * whole stream back and compare it to what was written.
 */
#ifdef CONFIG_FLASH_PAGE_LAYOUT
static void verify_multi_page_write_at_page_offset(size_t page_offset)
{
	static uint8_t pattern[TESTBUF_SIZE];
	/* End the stream at the end of the third page, so it crosses two page boundaries */
	size_t len = (3 * page_size) - page_offset;
	int rc;

	zassume_true(page_size <= MAX_PAGE_SIZE, "page size is too large");

	/* Byte pattern without the erase value, so erased data can't pass as written */
	for (size_t i = 0; i < len; i++) {
		pattern[i] = (i % 254) + 1;
	}

	init_target();

	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE + page_offset,
			       FLASH_AVAILABLE - page_offset, false, NULL);
	zassert_equal(rc, 0, "expected success");

	rc = stream_flash_buffered_write(&ctx, pattern, len, true);
	zassert_equal(rc, 0, "expected success");

	rc = flash_read(fdev, FLASH_BASE + page_offset, read_buf, len);
	zassert_equal(rc, 0, "should succeed");

	for (size_t i = 0; i < len; i++) {
		zassert_equal(read_buf[i], pattern[i],
			      "mismatch at stream offset %zu (flash offset 0x%lx): "
			      "expected 0x%02x, got 0x%02x",
			      i, (long)(FLASH_BASE + page_offset + i), pattern[i], read_buf[i]);
	}
}

ZTEST(lib_stream_flash, test_stream_flash_buffered_write_multi_page_aligned_offset)
{
	verify_multi_page_write_at_page_offset(0);
}

ZTEST(lib_stream_flash, test_stream_flash_buffered_write_multi_page_unaligned_offset)
{
	verify_multi_page_write_at_page_offset(ROUND_UP(56, flash_get_write_block_size(fdev)));
}

ZTEST(lib_stream_flash, test_stream_flash_bytes_written)
{
	int rc;
	size_t offset;

	init_target();

	/* Verify that the offset is retained across failed downloads */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN + 128, false);
	zassert_equal(rc, 0, "expected success");

	/* First page should be written */
	VERIFY_WRITTEN(0, BUF_LEN);

	/* Fill rest of the page */
	offset = stream_flash_bytes_written(&ctx);
	zassert_equal(offset, BUF_LEN, "offset should match buf size");

	/* Fill up the buffer MINUS 128 to verify that write_buf_pos is kept */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN - 128, false);
	zassert_equal(rc, 0, "expected success");

	/* Second page should be written */
	VERIFY_WRITTEN(BUF_LEN, BUF_LEN);
}

ZTEST(lib_stream_flash, test_stream_flash_bytes_buffered)
{
	int rc;
	size_t buffered;

	init_target();

	/* Initially no bytes should be buffered */
	buffered = stream_flash_bytes_buffered(&ctx);
	zassert_equal(buffered, 0, "expected no buffered bytes");

	/* Write partial buffer */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN - 128, false);
	zassert_equal(rc, 0, "expected success");

	/* Verify buffered bytes */
	buffered = stream_flash_bytes_buffered(&ctx);
	zassert_equal(buffered, BUF_LEN - 128, "expected buffered bytes");

	/* Write remaining buffer */
	rc = stream_flash_buffered_write(&ctx, write_buf, 128, false);
	zassert_equal(rc, 0, "expected success");

	/* After auto-flush, no bytes should be buffered */
	buffered = stream_flash_bytes_buffered(&ctx);
	zassert_equal(buffered, 0, "expected no buffered bytes");

	/* Write more than buffer size to trigger auto-flush */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN + 128, false);
	zassert_equal(rc, 0, "expected success");

	/* Verify buffered bytes */
	buffered = stream_flash_bytes_buffered(&ctx);
	zassert_equal(buffered, 128, "expected remaining buffered bytes after auto-flush");
}

ZTEST(lib_stream_flash, test_stream_flash_buf_size_greater_than_page_size)
{
	int rc;
	const struct flash_parameters *fparam = flash_get_parameters(fdev);

	/* To illustrate that other params does not trigger error */
	rc = stream_flash_init(&ctx, fdev, generic_buf, fparam->write_block_size, 0,
			       FLASH_AVAILABLE, false, NULL);
	zassert_equal(rc, 0, "expected success");

	/* Only change buf_len param */
	rc = stream_flash_init(&ctx, fdev, generic_buf, 0x10000, 0, FLASH_AVAILABLE, false, NULL);
	zassert_true(rc < 0, "expected failure");
}
#endif

#ifdef CONFIG_FLASH_PAGE_LAYOUT
static int bad_read(const struct device *dev, off_t off, void *data, size_t len)
{
	return -EINVAL;
}

static int fake_write(const struct device *dev, off_t off, const void *data, size_t len)
{
	return 0;
}

static int bad_write(const struct device *dev, off_t off, const void *data, size_t len)
{
	return -EINVAL;
}

/* Forwarders that delegate to the real flash driver API for callbacks not under test.
 */
static int forward_erase(const struct device *dev, off_t off, size_t len)
{
	ARG_UNUSED(dev);
	erase_count++;
	return api->erase(fdev, off, len);
}
#endif

#ifdef CONFIG_FLASH_PAGE_LAYOUT
static int forward_read(const struct device *dev, off_t off, void *data, size_t len)
{
	ARG_UNUSED(dev);
	return api->read(fdev, off, data, len);
}

static const struct flash_parameters *forward_get_parameters(const struct device *dev)
{
	ARG_UNUSED(dev);
	return api->get_parameters(fdev);
}

static void forward_page_layout(const struct device *dev,
				const struct flash_pages_layout **lay,
				size_t *lay_size)
{
	ARG_UNUSED(dev);
	api->page_layout(fdev, lay, lay_size);
}
#endif

/* Fake flash APIs used by test_stream_flash_buffered_write_callback. The instances must live in
 * the flash driver API iterable section (declared via DEVICE_API) so that DEVICE_API_GET passes
 * its class assertion when the test routes flash_* calls through a fake device.
 */

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static DEVICE_API(flash, fake_api_fake_write) = {
	.read = bad_read,
	.write = fake_write,
	.erase = forward_erase,
	.get_parameters = forward_get_parameters,
	.page_layout = forward_page_layout,
};

static DEVICE_API(flash, fake_api_bad_write) = {
	.read = bad_read,
	.write = bad_write,
	.erase = forward_erase,
	.get_parameters = forward_get_parameters,
	.page_layout = forward_page_layout,
};

/* Fake flash API used by test_stream_flash_auto_erase_* tests to track erase operations
 * and verify automatic erasure behavior, including default enablement, explicit disabling,
 * and per-instance configuration.
 */

static DEVICE_API(flash, fake_api_count_erase) = {
	.read = forward_read,
	.write = fake_write,
	.erase = forward_erase,
	.get_parameters = forward_get_parameters,
	.page_layout = forward_page_layout,
};

ZTEST(lib_stream_flash, test_stream_flash_buffered_write_callback)
{
	int rc;

	init_target();

	/* Trigger verification in callback */
	cb_buf = generic_buf;
	cb_len = BUF_LEN;
	cb_offset = FLASH_BASE;

	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN + 128, false);
	zassert_equal(rc, 0, "expected success");

	cb_len = BUF_LEN;
	cb_offset = FLASH_BASE + BUF_LEN;

	/* Fill rest of the buffer */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN - 128, false);
	zassert_equal(rc, 0, "expected success");
	VERIFY_WRITTEN(BUF_LEN, BUF_LEN);

	/* Fill half of the buffer and flush it to flash */
	cb_len = BUF_LEN/2;
	cb_offset = FLASH_BASE + (2 * BUF_LEN);

	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN/2, true);
	zassert_equal(rc, 0, "expected success");

	/* Ensure that failing callback trickles up to caller */
	cb_ret = -EFAULT;
	cb_buf = NULL; /* Don't verify other parameters of the callback */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN, true);
	zassert_equal(rc, -EFAULT, "expected failure from callback");
	/* Expect that the BUF_LEN of bytes got stuck in buffer as the  verification callback
	 * failed.
	 */
	zassert_equal(ctx.buf_bytes, BUF_LEN, "Expected bytes to be left in buffer");

	struct device fake_dev = *ctx.fdev;
	struct stream_flash_ctx bad_ctx = ctx;
	struct stream_flash_ctx cmp_ctx;

	/* Using fake write here because after previous write, with faked callback failure,
	 * the flash is already written and real flash_write would cause failure.
	 */
	fake_dev.api = &fake_api_fake_write;
	bad_ctx.fdev = &fake_dev;
	/* Trigger erase attempt */
	cmp_ctx = bad_ctx;
	/* Just flush buffer */
	rc = stream_flash_buffered_write(&bad_ctx, write_buf, 0, true);
	zassert_equal(rc, -EINVAL, "expected failure from flash_sync got %d", rc);
	zassert_equal(ctx.buf_bytes, BUF_LEN, "Expected bytes to be left in buffer");

	/* Pretend flashed context and attempt write write block - 1 bytes to trigger unaligned
	 * write; the write needs to fail so that we could check that context does not get modified.
	 */
	fake_dev.api = &fake_api_bad_write;
	bad_ctx.callback = NULL;
	bad_ctx.buf_bytes = 0;
	cmp_ctx = bad_ctx;
	size_t wblock = flash_get_write_block_size(ctx.fdev);
	size_t tow = (wblock == 1) ? 1 : wblock - 1;

	rc = stream_flash_buffered_write(&bad_ctx, write_buf, tow, true);
	zassert_equal(rc, -EINVAL, "expected failure from flash_sync got %d", rc);
	zassert_equal(cmp_ctx.bytes_written, bad_ctx.bytes_written,
		      "Expected bytes_written not modified");
	/* The write failed but bytes have already been added to buffer and buffer offset
	 * increased.
	 */
	zassert_equal(bad_ctx.buf_bytes, cmp_ctx.buf_bytes + tow,
		      "Expected %d bytes added to buffer", tow);
}
#endif

ZTEST(lib_stream_flash, test_stream_flash_flush)
{
	int rc;

	init_target();

	/* Perform flush with NULL data pointer and 0 length */
	rc = stream_flash_buffered_write(&ctx, NULL, 0, true);
	zassert_equal(rc, 0, "expected success");
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT) && defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE)
ZTEST(lib_stream_flash, test_stream_flash_buffered_write_whole_page)
{
	int rc;

	init_target();
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, true,
			       stream_flash_callback);
	zassert_equal(rc, 0, "expected success");

	/* Write all bytes of a page, verify that next page is not erased */

	/* First fill two pages with data */
	rc = stream_flash_buffered_write(&ctx, write_buf, page_size * 2, true);
	zassert_equal(rc, 0, "expected success");

	VERIFY_WRITTEN(0, page_size);
	VERIFY_WRITTEN(page_size, page_size);

	/* Reset stream_flash context */
	memset(&ctx, 0, sizeof(ctx));
	memset(generic_buf, 0, BUF_LEN);
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, true,
			       stream_flash_callback);
	zassert_equal(rc, 0, "expected success");

	/* Write all bytes of a page, verify that next page is not erased */
	rc = stream_flash_buffered_write(&ctx, write_buf, page_size, true);
	zassert_equal(rc, 0, "expected success");

	/* Second page should not be erased */
	VERIFY_WRITTEN(page_size, page_size);
}
#endif

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static size_t write_and_save_progress(size_t bytes, const char *save_key)
{
	int rc;
	size_t bytes_written;

	rc = stream_flash_buffered_write(&ctx, write_buf, bytes, true);
	zassert_equal(rc, 0, "expected success");

	bytes_written = stream_flash_bytes_written(&ctx);
	zassert_true(bytes_written > 0, "expected bytes to be written");

	if (save_key) {
		rc = stream_flash_progress_save(&ctx, save_key);
		zassert_equal(rc, 0, "expected success");
	}

	return bytes_written;
}

static void clear_all_progress(void)
{
	(void) settings_delete(progress_key);
}
#endif

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static size_t load_progress(const char *load_key)
{
	int rc;

	rc = stream_flash_progress_load(&ctx, progress_key);
	zassert_equal(rc, 0, "expected success");

	return stream_flash_bytes_written(&ctx);
}
#endif

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
ZTEST(lib_stream_flash, test_stream_flash_progress_api)
{
	int rc;

	clear_all_progress();
	init_target();

	/* Test save parameter validation */
	rc = stream_flash_progress_save(NULL, progress_key);
	zassert_true(rc < 0, "expected error since ctx is NULL");

	rc = stream_flash_progress_save(&ctx, NULL);
	zassert_true(rc < 0, "expected error since key is NULL");

	rc = stream_flash_progress_save(&ctx, progress_key);
	zassert_equal(rc, 0, "expected success");

	(void) write_and_save_progress(BUF_LEN, progress_key);

	/* Test load parameter validation */
	rc = stream_flash_progress_load(NULL, progress_key);
	zassert_true(rc < 0, "expected error since ctx is NULL");

	rc = stream_flash_progress_load(&ctx, NULL);
	zassert_true(rc < 0, "expected error since key is NULL");

	rc = stream_flash_progress_load(&ctx, progress_key);
	zassert_equal(rc, 0, "expected success");

	/* Test clear parameter validation */
	rc = stream_flash_progress_clear(NULL, progress_key);
	zassert_true(rc < 0, "expected error since ctx is NULL");

	rc = stream_flash_progress_clear(&ctx, NULL);
	zassert_true(rc < 0, "expected error since key is NULL");

	rc = stream_flash_progress_clear(&ctx, progress_key);
	zassert_equal(rc, 0, "expected success");
}
#endif

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
ZTEST(lib_stream_flash, test_stream_flash_progress_resume)
{
	int rc;
	size_t bytes_written_old;
	size_t bytes_written;
	size_t erased_up_to_old;

	clear_all_progress();
	init_target();
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, 
					IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE), stream_flash_callback);
	zassert_equal(rc, 0, "expected success");

	bytes_written_old = stream_flash_bytes_written(&ctx);
	erased_up_to_old = ctx.erased_up_to;

	/* Test load with zero bytes_written */
	rc = stream_flash_progress_save(&ctx, progress_key);
	zassert_equal(rc, 0, "expected success");

	rc = stream_flash_progress_load(&ctx, progress_key);
	zassert_equal(rc, 0, "expected success");

	bytes_written = stream_flash_bytes_written(&ctx);
	zassert_equal(bytes_written, bytes_written_old,
		      "expected bytes_written to be unchanged");
#ifdef CONFIG_FLASH_HAS_EXPLICIT_ERASE
	zassert_equal(ctx.erased_up_to, erased_up_to_old,
		      "expected erase offset to be unchanged");
#endif

	clear_all_progress();
	init_target();
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE,
			       IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE), stream_flash_callback);
	zassert_equal(rc, 0, "expected success");

	/* Write some data and save the progress */
	bytes_written_old = write_and_save_progress(page_size * 2,
						    progress_key);

#ifdef CONFIG_FLASH_HAS_EXPLICIT_ERASE
	zassert_false(ctx.erased_up_to == 0, "expected pages to be erased");
#endif

	erased_up_to_old = ctx.erased_up_to;

	init_target();
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE,
			       IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE), stream_flash_callback);
	zassert_equal(rc, 0, "expected success");

	/* Load the previous progress */
	bytes_written = load_progress(progress_key);
	zassert_equal(bytes_written, bytes_written_old,
		      "expected bytes_written to be loaded");
#ifdef CONFIG_FLASH_HAS_EXPLICIT_ERASE
	zassert_equal(erased_up_to_old, ctx.erased_up_to,
		      "expected last erased page offset to be loaded");
#endif

	/* Check that outdated progress does not overwrite current progress */
	init_target();
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE,
			       IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE), stream_flash_callback);
	zassert_equal(rc, 0, "expected success");

	(void) write_and_save_progress(BUF_LEN, progress_key);
	bytes_written_old = write_and_save_progress(BUF_LEN, NULL);
	bytes_written = load_progress(progress_key);
	zassert_equal(bytes_written, bytes_written_old,
		      "expected bytes_written to not be overwritten");
}
#endif

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
ZTEST(lib_stream_flash, test_stream_flash_progress_clear)
{
	int rc;
	size_t bytes_written_old;
	size_t bytes_written;
	off_t erase_offset_old;

	clear_all_progress();
	init_target();

	/* Test that progress is cleared. */
	(void) write_and_save_progress(BUF_LEN, progress_key);

	rc = stream_flash_progress_clear(&ctx, progress_key);
	zassert_equal(rc, 0, "expected success");

	init_target();

	bytes_written_old = stream_flash_bytes_written(&ctx);
	erase_offset_old = ctx.erased_up_to;

	rc = stream_flash_progress_load(&ctx, progress_key);
	zassert_equal(rc, 0, "expected success");

	bytes_written = stream_flash_bytes_written(&ctx);
	zassert_equal(bytes_written, bytes_written_old,
		      "expected bytes_written to be unchanged");

	zassert_equal(ctx.erased_up_to, erase_offset_old,
		      "expected erase offset to be unchanged");
}
#endif

#if defined(CONFIG_FLASH_PAGE_LAYOUT) && defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE)
ZTEST(lib_stream_flash, test_stream_flash_auto_erase_enabled)
{
	int rc;
	struct device fake_dev = *fdev;

	init_target();
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, true,
			       stream_flash_callback);
	zassert_equal(rc, 0, "expected first initialization to succeed");

	fake_dev.api = &fake_api_count_erase;
	ctx.fdev = &fake_dev;

	erase_count = 0;

	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN, false);
	zassert_equal(rc, 0, "expected write to succeed");

	/* Test that when auto_erase is set to true
	 * automatic erase occurs.
	 */
	zassert_true(erase_count > 0, "expected automatic erase to be enabled");
}
#endif

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
ZTEST(lib_stream_flash, test_stream_flash_auto_erase_disabled)
{
	int rc;
	struct device fake_dev = *fdev;

	init_target();
	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, false,
			       stream_flash_callback);
	zassert_equal(rc, 0, "expected first initialization to succeed");

	fake_dev.api = &fake_api_count_erase;
	ctx.fdev = &fake_dev;

	erase_count = 0;

	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN, false);
	zassert_equal(rc, 0, "expected write to succeed");

	/* Test that when auto_erase is set to false,
	 * automatic erase is disabled.
	 */
	zassert_equal(erase_count, 0, "automatic erase should not be performed");
}
#endif

#if defined(CONFIG_FLASH_PAGE_LAYOUT) && defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE)
ZTEST(lib_stream_flash, test_stream_flash_auto_erase_per_instance)
{
	int rc;
	struct device fake_dev = *fdev;

	init_target();

	memset(&ctx1, 0, sizeof(ctx1));
	memset(generic_buf1, 0, sizeof(generic_buf1));

	rc = stream_flash_init(&ctx, fdev, generic_buf, BUF_LEN, FLASH_BASE, FLASH_AVAILABLE, false,
			       stream_flash_callback);
	zassert_equal(rc, 0, "expected first initialization to succeed");

	rc = stream_flash_init(&ctx1, fdev, generic_buf1, sizeof(generic_buf1),
			       FLASH_BASE + page_size, FLASH_AVAILABLE - page_size, true, NULL);
	zassert_equal(rc, 0, "expected second initialization to succeed");

	fake_dev.api = &fake_api_count_erase;
	ctx.fdev = &fake_dev;
	ctx1.fdev = &fake_dev;

	erase_count = 0;

	/* Tests that one context can be set to
	 * auto erase, and another can use manual
	 * erase in the same build.
	 */
	rc = stream_flash_buffered_write(&ctx, write_buf, BUF_LEN, false);
	zassert_equal(rc, 0, "expected first write to succeed");

	zassert_equal(erase_count, 0, "first context should not perform automatic erase");

	rc = stream_flash_buffered_write(&ctx1, write_buf, BUF_LEN, false);
	zassert_equal(rc, 0, "expected second write to succeed");

	zassert_true(erase_count > 0, "second context should perform automatic erase");
}
#endif

void lib_stream_flash_before(void *data)
{
	zassume_true(device_is_ready(fdev), "Device is not ready");

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	api = fdev->api;
	api->page_layout(fdev, &layout, &layout_size);

	page_size = layout->pages_size;
	zassume_true((page_size > BUF_LEN), "page size is not enough");
#endif
}

ZTEST_SUITE(lib_stream_flash, NULL, NULL, lib_stream_flash_before, NULL, NULL);
