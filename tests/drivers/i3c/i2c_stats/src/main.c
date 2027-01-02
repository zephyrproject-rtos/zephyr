/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/stats/stats.h>
#include <zephyr/ztest.h>

#define TEST_I2C_ADDR 0x50

static const struct device *const ctrl = DEVICE_DT_GET(DT_NODELABEL(test_i3c));

struct stat_lookup {
	const char *name;
	const uint32_t *value;
};

static int stat_lookup_cb(struct stats_hdr *hdr, void *arg, const char *name, uint16_t off)
{
	struct stat_lookup *lookup = arg;

	if (strcmp(name, lookup->name) != 0) {
		return 0;
	}

	lookup->value = (const uint32_t *)((const uint8_t *)hdr + off);

	return 1;
}

/* Read counter @p name of the statistics group named after @p dev. */
static uint32_t stat_get(const struct device *dev, const char *name)
{
	struct stats_hdr *hdr = stats_group_find(dev->name);
	struct stat_lookup lookup = {
		.name = name,
	};

	zassert_not_null(hdr, "%s has no statistics group", dev->name);
	(void)stats_walk(hdr, stat_lookup_cb, &lookup);
	zassert_not_null(lookup.value, "%s has no %s counter", dev->name, name);

	return *lookup.value;
}

ZTEST(i2c_stats, test_i2c_transfer_counted_in_controller_group)
{
	uint8_t buf[3] = {0};
	uint32_t calls = stat_get(ctrl, "transfer_call_count");
	uint32_t msgs = stat_get(ctrl, "message_count");
	uint32_t written = stat_get(ctrl, "bytes_written");

	/* vnd,i3c fails every transfer, which is counted all the same */
	zassert_equal(i2c_write(ctrl, buf, sizeof(buf), TEST_I2C_ADDR), -ENOTSUP);

	zassert_equal(stat_get(ctrl, "transfer_call_count"), calls + 1U);
	zassert_equal(stat_get(ctrl, "message_count"), msgs + 1U);
	zassert_equal(stat_get(ctrl, "bytes_written"), written + sizeof(buf));
}

static void *i2c_stats_setup(void)
{
	zassert_true(device_is_ready(ctrl), "%s is not ready", ctrl->name);

	return NULL;
}

ZTEST_SUITE(i2c_stats, NULL, i2c_stats_setup, NULL, NULL, NULL);
