/*
 * Copyright (c) 2019 Vestas Wind Systems A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/eeprom.h>
#include <zephyr/ztest.h>

/* There is no obvious way to pass this to tests, so use a global */
ZTEST_BMEM static const struct device *eeprom;

/* Test retrieval of eeprom size */
ZTEST_USER(eeprom, test_size)
{
	size_t size;

	size = eeprom_get_size(eeprom);
	zassert_not_equal(0, size, "Unexpected size of zero bytes");
}

/* Test write outside eeprom area */
ZTEST_USER(eeprom, test_out_of_bounds)
{
	const uint8_t data[4] = { 0x01, 0x02, 0x03, 0x03 };
	size_t size;
	int rc;

	size = eeprom_get_size(eeprom);

	rc = eeprom_write(eeprom, size - 1, data, sizeof(data));
	zassert_equal(-EINVAL, rc, "Unexpected error code (%d)", rc);
}

/* Test write and rewrite */
ZTEST_USER(eeprom, test_write_rewrite)
{
	const uint8_t wr_buf1[4] = { 0xFF, 0xEE, 0xDD, 0xCC };
	const uint8_t wr_buf2[sizeof(wr_buf1)] = { 0xAA, 0xBB, 0xCC, 0xDD };
	uint8_t rd_buf[sizeof(wr_buf1)];
	size_t size;
	off_t address;
	int rc;

	size = eeprom_get_size(eeprom);

	address = 0;
	while (address < MIN(size, 16)) {
		rc = eeprom_write(eeprom, address, wr_buf1, sizeof(wr_buf1));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = eeprom_read(eeprom, address, rd_buf, sizeof(rd_buf));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = memcmp(wr_buf1, rd_buf, sizeof(wr_buf1));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		address += sizeof(wr_buf1);
	}

	address = 0;
	while (address < MIN(size, 16)) {
		rc = eeprom_write(eeprom, address, wr_buf2, sizeof(wr_buf2));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = eeprom_read(eeprom, address, rd_buf, sizeof(rd_buf));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = memcmp(wr_buf2, rd_buf, sizeof(wr_buf2));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		address += sizeof(wr_buf2);
	}
}

/* Test write at fixed address */
ZTEST_USER(eeprom, test_write_at_fixed_address)
{
	const uint8_t wr_buf1[4] = { 0xFF, 0xEE, 0xDD, 0xCC };
	uint8_t rd_buf[sizeof(wr_buf1)];
	size_t size;
	const off_t address = 0;
	int rc;

	size = eeprom_get_size(eeprom);

	zassert_true(size >= sizeof(wr_buf1), "EEPROM too small: %zu < %zu", size, sizeof(wr_buf1));

	for (int i = 0; i < 16; i++) {
		rc = eeprom_write(eeprom, address, wr_buf1, sizeof(wr_buf1));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = eeprom_read(eeprom, address, rd_buf, sizeof(rd_buf));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = memcmp(wr_buf1, rd_buf, sizeof(wr_buf1));
		zassert_ok(rc, "Unexpected error code (%d)", rc);
	}
}

/* Test write one byte at a time */
ZTEST_USER(eeprom, test_write_byte)
{
	const uint8_t wr = 0x00;
	uint8_t rd = 0xff;
	int rc;

	for (off_t address = 0; address < 16; address++) {
		rc = eeprom_write(eeprom, address, &wr, 1);
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = eeprom_read(eeprom, address, &rd, 1);
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		zassert_equal(wr - rd, rc, "Unexpected error code (%d)", rc);
	}
}

/* Test write a pattern of bytes at increasing address */
ZTEST_USER(eeprom, test_write_at_increasing_address)
{
	const uint8_t wr_buf1[8] = {0xEE, 0xDD, 0xCC, 0xBB, 0xFF, 0xEE, 0xDD,
				    0xCC };
	uint8_t rd_buf[sizeof(wr_buf1)];
	int rc;

	for (off_t address = 0; address < 4; address++) {
		rc = eeprom_write(eeprom, address, wr_buf1, sizeof(wr_buf1));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = eeprom_read(eeprom, address, rd_buf, sizeof(rd_buf));
		zassert_ok(rc, "Unexpected error code (%d)", rc);

		rc = memcmp(wr_buf1, rd_buf, sizeof(wr_buf1));
		zassert_ok(rc, "Unexpected error code (%d)", rc);
	}
}

/* Test writing zero length data */
ZTEST_USER(eeprom, test_zero_length_write)
{
	const uint8_t wr_buf1[4] = { 0x10, 0x20, 0x30, 0x40 };
	const uint8_t wr_buf2[sizeof(wr_buf1)] = { 0xAA, 0xBB, 0xCC, 0xDD };
	uint8_t rd_buf[sizeof(wr_buf1)];
	int rc;

	rc = eeprom_write(eeprom, 0, wr_buf1, sizeof(wr_buf1));
	zassert_ok(rc, "Unexpected error code (%d)", rc);

	rc = eeprom_read(eeprom, 0, rd_buf, sizeof(rd_buf));
	zassert_ok(rc, "Unexpected error code (%d)", rc);

	rc = memcmp(wr_buf1, rd_buf, sizeof(wr_buf1));
	zassert_ok(rc, "Unexpected error code (%d)", rc);

	rc = eeprom_write(eeprom, 0, wr_buf2, 0);
	zassert_ok(rc, "Unexpected error code (%d)", rc);

	rc = eeprom_read(eeprom, 0, rd_buf, sizeof(rd_buf));
	zassert_ok(rc, "Unexpected error code (%d)", rc);

	rc = memcmp(wr_buf1, rd_buf, sizeof(wr_buf1));
	zassert_ok(rc, "Unexpected error code (%d)", rc);
}

ZTEST_USER(eeprom, test_addr_does_not_alias)
{
	const uint8_t low_pattern[4] = { 0xAA, 0xAA, 0xAA, 0xAA };
	const uint8_t high_pattern[4] = { 0x55, 0x55, 0x55, 0x55 };
	uint8_t rd_buf[4];
	const off_t low_offset = 0x00;
	const off_t high_offset = eeprom_get_size(eeprom) >> 2;
	int rc;

	rc = eeprom_write(eeprom, low_offset, low_pattern, sizeof(low_pattern));
	zassert_ok(rc, "Unexpected error code (%d)", rc);

	rc = eeprom_write(eeprom, high_offset, high_pattern, sizeof(high_pattern));
	zassert_ok(rc, "Unexpected error code (%d)", rc);

	rc = eeprom_read(eeprom, low_offset, rd_buf, sizeof(rd_buf));
	zassert_ok(rc, "Unexpected error code (%d)", rc);
	zassert_mem_equal(rd_buf, low_pattern, sizeof(low_pattern),
		"Write to high bank corrupted low bank data");

	rc = eeprom_read(eeprom, high_offset, rd_buf, sizeof(rd_buf));
	zassert_ok(rc, "Unexpected error code (%d)", rc);
	zassert_mem_equal(rd_buf, high_pattern, sizeof(high_pattern),
		"High bank did not retain its own data");
}

/* Test data survive when the changes fill the EEPROM page and it is compacted */
ZTEST_USER(eeprom, test_write_until_page_compaction)
{
	const size_t last = eeprom_get_size(eeprom) - sizeof(uint32_t);
	const uint32_t first_pattern = 0xA5A5A5A5U;
	const uint32_t last_pattern = 0x5A5A5A5AU;
	uint32_t rd;
	int rc;

	rc = eeprom_write(eeprom, last, &last_pattern, sizeof(last_pattern));
	zassert_ok(rc, "Unexpected error code (%d)", rc);

	for (uint32_t i = 0; i < 512; i++) {
		const uint32_t wr = first_pattern ^ i;

		rc = eeprom_write(eeprom, 0, &wr, sizeof(wr));
		zassert_ok(rc, "Unexpected error code (%d) at write %u", rc, i);

		rc = eeprom_read(eeprom, 0, &rd, sizeof(rd));
		zassert_ok(rc, "Unexpected error code (%d) at write %u", rc, i);
		zassert_equal(wr, rd, "Unexpected data 0x%08x at write %u", rd, i);
	}

	rc = eeprom_read(eeprom, last, &rd, sizeof(rd));
	zassert_ok(rc, "Unexpected error code (%d)", rc);
	zassert_equal(last_pattern, rd, "Data lost by page compaction (0x%08x)", rd);
}

static void *eeprom_setup(void)
{
	zassert_true(device_is_ready(eeprom), "EEPROM device not ready");

	return NULL;
}

ZTEST_SUITE(eeprom, NULL, eeprom_setup, NULL, NULL, NULL);

/* Run all of our tests on the given EEPROM device */
static void run_tests_on_eeprom(const struct device *dev)
{
	eeprom = dev;

	printk("Running tests on device \"%s\"\n", eeprom->name);
	k_object_access_grant(eeprom, k_current_get());
	ztest_run_all(NULL, false, 1, 1);
}

void test_main(void)
{
	const struct device *eeproms[] = {
		DT_FOREACH_CLASS_STATUS_OKAY(eeprom, DEVICE_DT_GET_COMMA)
	};

	for (int i = 0; i < ARRAY_SIZE(eeproms); i++) {
		run_tests_on_eeprom(eeproms[i]);
	}

	ztest_verify_all_test_suites_ran();
}
