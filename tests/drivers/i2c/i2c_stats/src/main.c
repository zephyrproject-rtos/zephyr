/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/stats/stats.h>
#include <zephyr/ztest.h>

#define TARGET_ADDR 0x20

static const struct device *const ctrl = DEVICE_DT_GET(DT_NODELABEL(i2c0));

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

/* Read counter @p name of the statistics group of the controller. */
static uint32_t stat_get(const char *name)
{
	struct stats_hdr *hdr = stats_group_find(ctrl->name);
	struct stat_lookup lookup = {
		.name = name,
	};

	zassert_not_null(hdr, "%s has no statistics group", ctrl->name);
	(void)stats_walk(hdr, stat_lookup_cb, &lookup);
	zassert_not_null(lookup.value, "%s has no %s counter", ctrl->name, name);

	return *lookup.value;
}

ZTEST(i2c_stats, test_transfer)
{
	uint8_t wr_buf[2] = {0};
	uint8_t rd_buf[3] = {0};
	uint32_t calls = stat_get("transfer_call_count");
	uint32_t msgs = stat_get("message_count");
	uint32_t written = stat_get("bytes_written");
	uint32_t read = stat_get("bytes_read");
	uint32_t errors = stat_get("transfer_error");

	zassert_ok(
		i2c_write_read(ctrl, TARGET_ADDR, wr_buf, sizeof(wr_buf), rd_buf, sizeof(rd_buf)));

	zassert_equal(stat_get("transfer_call_count"), calls + 1U);
	zassert_equal(stat_get("message_count"), msgs + 2U);
	zassert_equal(stat_get("bytes_written"), written + sizeof(wr_buf));
	zassert_equal(stat_get("bytes_read"), read + sizeof(rd_buf));
	zassert_equal(stat_get("transfer_error"), errors);
}

ZTEST(i2c_stats, test_failed_transfer)
{
	uint8_t buf = 0;
	uint32_t calls = stat_get("transfer_call_count");
	uint32_t errors = stat_get("transfer_error");

	/* No target answers at this address */
	zassert_true(i2c_write(ctrl, &buf, sizeof(buf), TARGET_ADDR + 1) < 0);

	zassert_equal(stat_get("transfer_call_count"), calls + 1U);
	zassert_equal(stat_get("transfer_error"), errors + 1U);
}

static int target_ack(struct i2c_target_config *config)
{
	ARG_UNUSED(config);

	return 0;
}

static int target_write_received(struct i2c_target_config *config, uint8_t val)
{
	ARG_UNUSED(config);
	ARG_UNUSED(val);

	return 0;
}

static int target_read(struct i2c_target_config *config, uint8_t *val)
{
	ARG_UNUSED(config);

	*val = 0U;

	return 0;
}

static void *i2c_stats_setup(void)
{
	static const struct i2c_target_callbacks callbacks = {
		.write_requested = target_ack,
		.write_received = target_write_received,
		.read_requested = target_read,
		.read_processed = target_read,
		.stop = target_ack,
	};
	static struct i2c_target_config target = {
		.address = TARGET_ADDR,
		.callbacks = &callbacks,
	};

	zassert_true(device_is_ready(ctrl), "%s is not ready", ctrl->name);
	zassert_ok(i2c_target_register(ctrl, &target));

	return NULL;
}

ZTEST_SUITE(i2c_stats, NULL, i2c_stats_setup, NULL, NULL, NULL);
