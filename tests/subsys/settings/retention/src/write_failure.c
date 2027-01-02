/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <settings_priv.h>
#include <zephyr/retention/retention.h>
#include <zephyr/settings/settings.h>
#include <zephyr/ztest.h>

/* Saving one setting writes the name, then the value, then the lengths header */
enum {
	WRITE_NONE,
	WRITE_NAME,
	WRITE_VALUE,
	WRITE_HEADER,
};

static int fail_on_write;
static int write_count;

int __real_retention_write(const struct device *dev, off_t offset, const uint8_t *buffer,
			   size_t size);

/* Fail a single write, all others (including the cleanup after the failure) go through */
int __wrap_retention_write(const struct device *dev, off_t offset, const uint8_t *buffer,
			   size_t size)
{
	write_count++;

	if (write_count == fail_on_write) {
		return -EIO;
	}

	return __real_retention_write(dev, offset, buffer, size);
}

static int count_loaded(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
			void *param)
{
	int *loaded = param;

	(*loaded)++;

	return 0;
}

static void save_with_failure(int failing_write, int expected_rc, int expected_loaded)
{
	const uint8_t value = 0x5a;
	int loaded = 0;
	int rc;

	write_count = 0;
	fail_on_write = failing_write;
	rc = settings_save_one("wrfail/value", &value, sizeof(value));
	fail_on_write = WRITE_NONE;

	zassert_ok(settings_load_subtree_direct("wrfail", count_loaded, &loaded));
	TC_PRINT("save returned %d (expected %d), settings stored: %d (expected %d)\n", rc,
		 expected_rc, loaded, expected_loaded);

	zassert_equal(loaded, expected_loaded);
	zassert_equal(rc, expected_rc, "settings_save_one() returned %d, expected %d", rc,
		      expected_rc);
}

ZTEST(settings_retention_write_failure, test_no_failure)
{
	save_with_failure(WRITE_NONE, 0, 1);
}

ZTEST(settings_retention_write_failure, test_name_write_fails)
{
	save_with_failure(WRITE_NAME, -EIO, 0);
}

ZTEST(settings_retention_write_failure, test_value_write_fails)
{
	save_with_failure(WRITE_VALUE, -EIO, 0);
}

ZTEST(settings_retention_write_failure, test_header_write_fails)
{
	save_with_failure(WRITE_HEADER, -EIO, 0);
}

/* A failed save must not leave any data behind, also when it is longer than 255 bytes */
ZTEST(settings_retention_write_failure, test_large_value_cleanup)
{
	const struct device *dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_settings_partition));
	static const char name[] = "wrfail/value";
	static uint8_t value[SETTINGS_MAX_VAL_LEN];
	static uint8_t stored[2 * sizeof(uint16_t) + sizeof(name) - 1 + sizeof(value)];
	size_t left = 0;

	memset(value, 0x5a, sizeof(value));
	write_count = 0;
	fail_on_write = WRITE_HEADER;
	(void)settings_save_one(name, value, sizeof(value));
	fail_on_write = WRITE_NONE;

	zassert_ok(retention_read(dev, 0, stored, sizeof(stored)));

	ARRAY_FOR_EACH(stored, i) {
		if (stored[i] != 0) {
			left++;
		}
	}

	zassert_equal(left, 0, "%zu of %zu bytes not cleared", left, sizeof(stored));
}

static void before(void *fixture)
{
	zassert_ok(settings_subsys_init());
	zassert_ok(settings_save_dst->cs_itf->csi_save_start(settings_save_dst));
}

ZTEST_SUITE(settings_retention_write_failure, NULL, NULL, before, NULL, NULL);
