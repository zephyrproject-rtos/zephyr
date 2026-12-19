/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#include "common.h"

#ifdef CONFIG_ADS7142_MODE_MANUAL

static void *manual_setup(void)
{
	zassert_true(device_is_ready(ads), "ADS7142 not ready");
	return NULL;
}

/*
 * Suite ads7142_manual: runs on the emulator and on real hardware.
 */

ZTEST(ads7142_manual, test_fetch_in_range)
{
	struct sensor_value v;

	zassert_ok(sensor_sample_fetch(ads));

	zassert_ok(sensor_channel_get(ads, CHAN_CH0, &v));
	zassert_between_inclusive(sensor_value_to_micro(&v), 0, ADS7142_AVDD_UV);

	if (ADS7142_DUAL) {
		zassert_ok(sensor_channel_get(ads, CHAN_CH1, &v));
		zassert_between_inclusive(sensor_value_to_micro(&v), 0, ADS7142_AVDD_UV);
	} else {
		zassert_equal(sensor_channel_get(ads, CHAN_CH1, &v), -ENOTSUP);
	}
}

ZTEST(ads7142_manual, test_voltage_is_ch0)
{
	struct sensor_value ch0;
	struct sensor_value volt;

	zassert_ok(sensor_sample_fetch(ads));
	zassert_ok(sensor_channel_get(ads, CHAN_CH0, &ch0));
	zassert_ok(sensor_channel_get(ads, SENSOR_CHAN_VOLTAGE, &volt));
	zassert_equal(sensor_value_to_micro(&ch0), sensor_value_to_micro(&volt));
}

ZTEST(ads7142_manual, test_unsupported_channel)
{
	struct sensor_value v;

	zassert_ok(sensor_sample_fetch(ads));
	zassert_equal(sensor_channel_get(ads, SENSOR_CHAN_ACCEL_X, &v), -ENOTSUP);
}

ZTEST(ads7142_manual, test_fetch_single_channel_unsupported)
{
	zassert_equal(sensor_sample_fetch_chan(ads, SENSOR_CHAN_VOLTAGE), -ENOTSUP);
}

ZTEST(ads7142_manual, test_no_trigger_api)
{
	const struct sensor_trigger trig = {
		.type = SENSOR_TRIG_THRESHOLD,
		.chan = SENSOR_CHAN_VOLTAGE,
	};
	/* Without trigger support the API slots are empty (-ENOSYS from the subsystem),
	 * with it the driver rejects threshold use in manual mode itself.
	 */
	const int expected = IS_ENABLED(CONFIG_ADS7142_TRIGGER) ? -ENOTSUP : -ENOSYS;

	zassert_equal(set_attr_uv(SENSOR_CHAN_VOLTAGE, SENSOR_ATTR_UPPER_THRESH, 1000000),
		      expected);
	zassert_equal(sensor_trigger_set(ads, &trig, NULL), expected);
}

ZTEST_SUITE(ads7142_manual, NULL, manual_setup, NULL, NULL, NULL);

/*
 * Suite ads7142_manual_emul: register level checks, emulator only.
 */
#ifdef CONFIG_EMUL_ADS7142

static struct ads7142_emul_counters init_cnt;

/* Snapshot after driver init, before any suite clears the counters */
static int snapshot_init_counters(void)
{
	ads7142_emul_get_counters(ads_emul, &init_cnt);
	return 0;
}
SYS_INIT(snapshot_init_counters, APPLICATION, 99);

static void *manual_emul_setup(void)
{
	zassert_true(device_is_ready(ads), "ADS7142 not ready");
	return NULL;
}

static void manual_emul_before(void *fixture)
{
	ARG_UNUSED(fixture);
	ads7142_emul_clear_counters(ads_emul);
}

ZTEST(ads7142_manual_emul, test_init_sequence)
{
	zassert_equal(init_cnt.resets, 1, "soft reset count %u", init_cnt.resets);
	zassert_equal(init_cnt.offcals, 1, "offset calibration count %u", init_cnt.offcals);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_WKEY), 0x00, "reset key left unlocked");
}

ZTEST(ads7142_manual_emul, test_init_registers)
{
	zassert_equal(emul_reg(ADS7142_EMUL_REG_CHANNEL_INPUT_CFG), 0x03);
	if (ADS7142_DUAL) {
		zassert_equal(emul_reg(ADS7142_EMUL_REG_OPMODE_SEL),
			      ADS7142_EMUL_OPMODE_MANUAL_AUTO_SEQ);
		zassert_equal(emul_reg(ADS7142_EMUL_REG_AUTO_SEQ_CHEN), 0x03);
	} else {
		zassert_equal(emul_reg(ADS7142_EMUL_REG_OPMODE_SEL),
			      ADS7142_EMUL_OPMODE_MANUAL_CH0);
	}
}

ZTEST(ads7142_manual_emul, test_fetch_converts_codes)
{
	struct sensor_value v;

	ads7142_emul_set_input(ads_emul, 0, 0x800);
	ads7142_emul_set_input(ads_emul, 1, 0x400);
	zassert_ok(sensor_sample_fetch(ads));

	zassert_ok(sensor_channel_get(ads, CHAN_CH0, &v));
	zassert_equal(sensor_value_to_micro(&v), 1650000);

	if (ADS7142_DUAL) {
		zassert_ok(sensor_channel_get(ads, CHAN_CH1, &v));
		zassert_equal(sensor_value_to_micro(&v), 825000);
	}
}

ZTEST(ads7142_manual_emul, test_fetch_limits)
{
	struct sensor_value v;

	ads7142_emul_set_input(ads_emul, 0, 0xFFF);
	ads7142_emul_set_input(ads_emul, 1, 0x000);
	zassert_ok(sensor_sample_fetch(ads));

	/* 4095 * 3.3 V / 4096 */
	zassert_ok(sensor_channel_get(ads, CHAN_CH0, &v));
	zassert_equal(v.val1, 3);
	zassert_equal(v.val2, 299194);

	if (ADS7142_DUAL) {
		zassert_ok(sensor_channel_get(ads, CHAN_CH1, &v));
		zassert_equal(sensor_value_to_micro(&v), 0);
	}
}

ZTEST(ads7142_manual_emul, test_fetch_sequence)
{
	struct ads7142_emul_counters cnt;

	zassert_ok(sensor_sample_fetch(ads));
	ads7142_emul_get_counters(ads_emul, &cnt);

	zassert_equal(cnt.data_reads, 1);
	if (ADS7142_DUAL) {
		/* Auto-sequence: start before the read, abort after it */
		zassert_equal(cnt.seq_starts, 1);
		zassert_equal(cnt.seq_aborts, 1);
	}
	zassert_false(ads7142_emul_running(ads_emul), "sequence left running");
}

ZTEST_SUITE(ads7142_manual_emul, NULL, manual_emul_setup, manual_emul_before, NULL, NULL);

#endif /* CONFIG_EMUL_ADS7142 */
#endif /* CONFIG_ADS7142_MODE_MANUAL */
