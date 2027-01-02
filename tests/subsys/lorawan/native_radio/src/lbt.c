/*
 * SPDX-FileCopyrightText: Copyright RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/lora/lora_fake.h>

#include "radio.h"

DEFINE_FFF_GLOBALS;

#define LBT_FREQ         922100000U
#define LBT_BANDWIDTH_HZ 200000U
#define LBT_THRESHOLD    (-65)
#define LBT_SCAN_MS      6U

static int lbt_busy(const struct device *dev, uint32_t frequency, uint32_t bandwidth_hz,
		    int16_t threshold_dbm, k_timeout_t duration)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(frequency);
	ARG_UNUSED(bandwidth_hz);
	ARG_UNUSED(threshold_dbm);
	ARG_UNUSED(duration);

	return 1;
}

static int lbt_absent(const struct device *dev, uint32_t frequency, uint32_t bandwidth_hz,
		      int16_t threshold_dbm, k_timeout_t duration)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(frequency);
	ARG_UNUSED(bandwidth_hz);
	ARG_UNUSED(threshold_dbm);
	ARG_UNUSED(duration);

	return -ENOSYS;
}

static void *setup(void)
{
	zassert_ok(radio_init(DEVICE_DT_GET(DT_ALIAS(lora0))));

	return NULL;
}

static int sense(void)
{
	return radio_lbt(LBT_FREQ, LBT_BANDWIDTH_HZ, LBT_THRESHOLD, LBT_SCAN_MS);
}

ZTEST(lorawan_native_radio_lbt, test_clear_channel_passes_the_terms_through)
{
	zassert_ok(sense());

	zassert_equal(fake_lora_lbt_fake.call_count, 1);
	zassert_equal(fake_lora_lbt_fake.arg1_val, LBT_FREQ);
	zassert_equal(fake_lora_lbt_fake.arg2_val, LBT_BANDWIDTH_HZ);
	zassert_equal(fake_lora_lbt_fake.arg3_val, LBT_THRESHOLD);
	zassert_equal(fake_lora_lbt_fake.arg4_val.ticks, K_MSEC(LBT_SCAN_MS).ticks);
}

ZTEST(lorawan_native_radio_lbt, test_busy_channel_becomes_ebusy)
{
	fake_lora_lbt_fake.custom_fake = lbt_busy;

	zassert_equal(sense(), -EBUSY);
}

ZTEST(lorawan_native_radio_lbt, test_error_is_reported_as_it_came)
{
	fake_lora_lbt_fake.return_val = -EIO;

	zassert_equal(sense(), -EIO);
}

/*
 * Without the operation the measurement is built out of lora_config_gfsk()
 * and lora_rssi(), which CONFIG_LORA_GFSK leaves out of this build.
 */
ZTEST(lorawan_native_radio_lbt, test_no_operation_and_no_fallback_is_enotsup)
{
	fake_lora_lbt_fake.custom_fake = lbt_absent;

	zassert_equal(sense(), -ENOTSUP);
}

ZTEST_SUITE(lorawan_native_radio_lbt, NULL, setup, NULL, NULL, NULL);
