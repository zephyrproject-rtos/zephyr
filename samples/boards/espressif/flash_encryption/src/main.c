/*
 * Copyright (c) 2022 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>

#include <esp_flash.h>
#include <spi_flash_mmap.h>
#include <soc.h>

#include <string.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(flash_encryption, CONFIG_LOG_DEFAULT_LEVEL);

#define SECTOR_SIZE     4096
#define FE_WRITE_ALIGN  32
#define DUMP_MAX        96
#define SURROUND_DUMP   16
#define MAX_TEST_REGION (3 * SECTOR_SIZE)

static void fill_seq(uint8_t *buf, size_t len, uint8_t start)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(start + i);
	}
}

/*
 * Dump plaintext reference, then the same flash range as ciphertext
 * (esp_flash_read, no decrypt) and as decrypted bytes (flash_read).
 */
static void dump_flash_views(const struct device *flash_device, off_t address, const uint8_t *plain,
			     size_t len, const char *phase)
{
	uint8_t buffer[DUMP_MAX];
	size_t dump_len = MIN(len, sizeof(buffer));

	LOG_INF("%s: plaintext", phase);
	LOG_HEXDUMP_INF(plain, dump_len, "");

	memset(buffer, 0, dump_len);
	esp_flash_read(NULL, buffer, address, dump_len);
	LOG_INF("%s: ciphertext (raw flash)", phase);
	LOG_HEXDUMP_INF(buffer, dump_len, "");

	memset(buffer, 0, dump_len);
	if (flash_read(flash_device, address, buffer, dump_len) != 0) {
		LOG_ERR("%s: decrypted flash_read failed at 0x%lx", phase, (unsigned long)address);
		return;
	}
	LOG_INF("%s: decrypted readback", phase);
	LOG_HEXDUMP_INF(buffer, dump_len, "");
}

/*
 * One contiguous dump: preserved head (if any) + window (+ start) + preserved
 * tail when it fits. Annotate which byte ranges are surroundings vs window.
 */
static void dump_window_with_surroundings(const struct device *flash_device, off_t region_base,
					  const uint8_t *region_plain, size_t region_len,
					  size_t win_off, size_t win_len, const char *phase)
{
	size_t head_len = (win_off > 0) ? MIN(SURROUND_DUMP, win_off) : 0;
	size_t head_off = win_off - head_len;
	size_t tail_off = win_off + win_len;
	size_t tail_len = (tail_off < region_len) ? MIN(SURROUND_DUMP, region_len - tail_off) : 0;
	size_t dump_off = head_off;
	size_t dump_len = MIN(DUMP_MAX, head_len + win_len + tail_len);
	size_t win_in_dump;
	size_t tail_in_dump;

	LOG_INF("%s: dump address=0x%lx length=%u", phase, (unsigned long)(region_base + dump_off),
		(unsigned int)dump_len);

	if (head_len > 0) {
		LOG_INF("%s: preserved head address=0x%lx length=%u (dump bytes 0..%u)", phase,
			(unsigned long)(region_base + head_off), (unsigned int)head_len,
			(unsigned int)(head_len - 1));
	}

	win_in_dump = MIN(win_len, dump_len - head_len);
	LOG_INF("%s: operation window address=0x%lx length=%u (dump bytes %u..%u)", phase,
		(unsigned long)(region_base + win_off), (unsigned int)win_len,
		(unsigned int)head_len, (unsigned int)(head_len + win_in_dump - 1));
	if (win_in_dump < win_len) {
		LOG_INF("%s: operation window truncated in dump (%u of %u bytes)", phase,
			(unsigned int)win_in_dump, (unsigned int)win_len);
	}

	tail_in_dump = dump_len - head_len - win_in_dump;
	if (tail_len > 0 && tail_in_dump > 0) {
		LOG_INF("%s: preserved tail address=0x%lx length=%u (dump bytes %u..%u)", phase,
			(unsigned long)(region_base + tail_off), (unsigned int)tail_in_dump,
			(unsigned int)(head_len + win_in_dump), (unsigned int)(dump_len - 1));
	} else if (tail_len > 0) {
		/* Large window left no room for the tail in the main dump. */
		LOG_INF("%s: preserved tail address=0x%lx length=%u (separate dump)", phase,
			(unsigned long)(region_base + tail_off), (unsigned int)tail_len);
	}

	dump_flash_views(flash_device, region_base + dump_off, &region_plain[dump_off], dump_len,
			 phase);

	if (tail_len > 0 && tail_in_dump == 0) {
		char label[80];

		snprintk(label, sizeof(label), "%s preserved tail", phase);
		dump_flash_views(flash_device, region_base + tail_off, &region_plain[tail_off],
				 tail_len, label);
	}
}

static int expect_buf(const struct device *flash_device, off_t address, const uint8_t *expected,
		      size_t len, const char *case_name)
{
	uint8_t actual[128];
	size_t offset = 0;

	while (offset < len) {
		size_t chunk = MIN(sizeof(actual), len - offset);

		memset(actual, 0, chunk);
		if (flash_read(flash_device, address + offset, actual, chunk) != 0) {
			LOG_ERR("%s: verify flash_read failed at 0x%lx", case_name,
				(unsigned long)(address + offset));
			return -1;
		}
		if (memcmp(actual, &expected[offset], chunk) != 0) {
			LOG_ERR("%s: verify mismatch at 0x%lx", case_name,
				(unsigned long)(address + offset));
			LOG_HEXDUMP_ERR(actual, chunk, "actual");
			LOG_HEXDUMP_ERR(&expected[offset], chunk, "expected");
			return -1;
		}
		offset += chunk;
	}

	LOG_INF("%s: PASS", case_name);
	return 0;
}

static void log_case_start(const char *case_name, const char *what, off_t address, size_t length)
{
	LOG_INF("--------");
	LOG_INF("%s: %s", case_name, what);
	LOG_INF("%s: address=0x%lx length=%u", case_name, (unsigned long)address,
		(unsigned int)length);
}

/* Original sample path: aligned 32-byte encrypt / raw / decrypt dump. */
static int test_aligned_encrypt_decrypt(const struct device *flash_device, off_t address)
{
	uint8_t plain[32];
	const char *case_name = "aligned write";

	log_case_start(case_name, "program 32 aligned bytes, show encrypt vs decrypt", address,
		       sizeof(plain));

	for (int k = 0; k < 32; k++) {
		plain[k] = k;
	}

	if (flash_erase(flash_device, address, SECTOR_SIZE) != 0) {
		LOG_ERR("%s: flash_erase failed", case_name);
		return -1;
	}
	if (flash_write(flash_device, address, plain, sizeof(plain)) != 0) {
		LOG_ERR("%s: flash_write failed", case_name);
		return -1;
	}

	dump_flash_views(flash_device, address, plain, sizeof(plain), case_name);

	return expect_buf(flash_device, address, plain, sizeof(plain), case_name);
}

/*
 * Pre-fill covering sectors, then flash_write the window. Neighbors must stay
 * intact (FE erase-before-write uses sector Read-Modify-Write).
 */
static int test_unaligned_write_case(const struct device *flash_device, off_t base, off_t offset,
				     size_t size, uint8_t pattern_start, const char *case_name,
				     const char *what)
{
	static uint8_t region_buf[MAX_TEST_REGION];
	static uint8_t expected[MAX_TEST_REGION];
	uint8_t window[128];
	off_t dest = base + offset;
	size_t region_base = ROUND_DOWN((size_t)dest, SECTOR_SIZE);
	size_t region_len = ROUND_UP((size_t)dest + size, SECTOR_SIZE) - region_base;
	size_t win_off = (size_t)dest - region_base;

	__ASSERT_NO_MSG(size <= sizeof(window));
	__ASSERT_NO_MSG(region_len <= MAX_TEST_REGION);

	log_case_start(case_name, what, dest, size);

	fill_seq(region_buf, region_len, 0);
	fill_seq(window, size, pattern_start);

	if (flash_write(flash_device, region_base, region_buf, region_len) != 0) {
		LOG_ERR("%s: setup flash_write failed", case_name);
		return -1;
	}
	if (flash_write(flash_device, dest, window, size) != 0) {
		LOG_ERR("%s: flash_write failed", case_name);
		return -1;
	}

	memcpy(expected, region_buf, region_len);
	memcpy(&expected[win_off], window, size);

	dump_window_with_surroundings(flash_device, region_base, expected, region_len, win_off,
				      size, case_name);

	return expect_buf(flash_device, region_base, expected, region_len, case_name);
}

static int test_unaligned_erase_case(const struct device *flash_device, off_t base, off_t erase_off,
				     size_t erase_len, const char *case_name, const char *what)
{
	static uint8_t region_buf[MAX_TEST_REGION];
	static uint8_t expected[MAX_TEST_REGION];
	off_t dest = base + erase_off;
	size_t region_len = ROUND_UP(erase_off + erase_len, SECTOR_SIZE);
	char phase[64];

	__ASSERT_NO_MSG(region_len <= MAX_TEST_REGION);
	__ASSERT_NO_MSG(erase_off + erase_len <= region_len);

	log_case_start(case_name, what, dest, erase_len);

	fill_seq(region_buf, region_len, 0);

	if (flash_write(flash_device, base, region_buf, region_len) != 0) {
		LOG_ERR("%s: setup flash_write failed", case_name);
		return -1;
	}

	snprintk(phase, sizeof(phase), "%s before erase", case_name);
	dump_window_with_surroundings(flash_device, base, region_buf, region_len, erase_off,
				      erase_len, phase);

	if (flash_erase(flash_device, dest, erase_len) != 0) {
		LOG_ERR("%s: flash_erase failed", case_name);
		return -1;
	}

	memcpy(expected, region_buf, region_len);
	memset(&expected[erase_off], 0xff, erase_len);

	snprintk(phase, sizeof(phase), "%s after erase", case_name);
	dump_window_with_surroundings(flash_device, base, expected, region_len, erase_off,
				      erase_len, phase);

	return expect_buf(flash_device, base, expected, region_len, case_name);
}

int main(void)
{
	const struct device *flash_device;
	off_t sector = PARTITION_OFFSET(storage_partition);
	int failures = 0;
	const size_t edge_len = 48;
	const size_t cross_len = 48;
	const off_t cross_off = SECTOR_SIZE - 16;

	flash_device = DEVICE_DT_GET(DT_CHOSEN(zephyr_flash_controller));
	if (!device_is_ready(flash_device)) {
		printk("%s: device not ready.\n", flash_device->name);
		return 0;
	}

	if (PARTITION_SIZE(storage_partition) < MAX_TEST_REGION) {
		LOG_ERR("storage_partition too small for cross-sector tests");
		return 1;
	}

	failures += test_aligned_encrypt_decrypt(flash_device, sector) != 0;

	failures += test_unaligned_write_case(
			    flash_device, sector, 0, edge_len, 0x10, "write unaligned head",
			    "write from sector start with non-sector-aligned length") != 0;
	failures +=
		test_unaligned_write_case(
			flash_device, sector, 16, FE_WRITE_ALIGN, 0x40, "write unaligned middle",
			"write entirely inside a sector (start and end unaligned)") != 0;
	failures += test_unaligned_write_case(
			    flash_device, sector, SECTOR_SIZE - edge_len, edge_len, 0x80,
			    "write unaligned tail",
			    "write ending at sector end from an unaligned start") != 0;
	failures += test_unaligned_write_case(
			    flash_device, sector, cross_off, cross_len, 0xa0,
			    "write unaligned cross-sector",
			    "write spanning the end of one sector into the next") != 0;

	failures += test_unaligned_erase_case(
			    flash_device, sector, 0, edge_len, "erase preserve tail",
			    "erase from sector start; keep bytes after the erase window") != 0;
	failures += test_unaligned_erase_case(
			    flash_device, sector, SECTOR_SIZE - edge_len, edge_len,
			    "erase preserve head",
			    "erase through sector end; keep bytes before the erase window") != 0;
	failures += test_unaligned_erase_case(
			    flash_device, sector, 16, edge_len, "erase preserve head and tail",
			    "erase a middle window; keep both sides of the sector") != 0;
	failures += test_unaligned_erase_case(
			    flash_device, sector, cross_off, cross_len, "erase cross-sector",
			    "erase spanning two sectors (preserve head, then preserve tail)") != 0;
	failures +=
		test_unaligned_erase_case(
			flash_device, sector, cross_off, SECTOR_SIZE + 32,
			"erase cross-sector with middle",
			"erase spanning two edges plus a full middle sector (0xFF refill)") != 0;

	if (failures != 0) {
		LOG_ERR("flash encryption sample: %d test(s) failed", failures);
		return 1;
	}

	LOG_INF("flash encryption sample: all tests passed");
	return 0;
}
