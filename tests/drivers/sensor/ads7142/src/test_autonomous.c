/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#include "common.h"

#ifdef CONFIG_ADS7142_MODE_AUTONOMOUS

/* Window above any sane AIN0 level: forces a low alert. On hardware AIN0 must be below this. */
#define FORCE_LOW_UV 3200000

#define ALERT_TIMEOUT    K_MSEC(500)
#define NO_ALERT_TIMEOUT K_MSEC(200)

/* ALERT_CHEN / flag bits of all configured channels */
#define ALL_CHAN (ADS7142_DUAL ? 0x03 : 0x01)

static K_SEM_DEFINE(alert_sem, 0, 100);
static atomic_t alert_count;
static bool disable_in_handler;

static const struct sensor_trigger thresh_trig = {
	.type = SENSOR_TRIG_THRESHOLD,
	.chan = SENSOR_CHAN_VOLTAGE,
};

static void alert_handler(const struct device *dev, const struct sensor_trigger *trig)
{
	ARG_UNUSED(trig);

	atomic_inc(&alert_count);
	if (disable_in_handler) {
		(void)sensor_trigger_set(dev, &thresh_trig, NULL);
	}
	k_sem_give(&alert_sem);
}

static void set_window(enum sensor_channel chan, int64_t low_uv, int64_t high_uv)
{
	zassert_ok(set_attr_uv(chan, SENSOR_ATTR_LOWER_THRESH, low_uv));
	zassert_ok(set_attr_uv(chan, SENSOR_ATTR_UPPER_THRESH, high_uv));
}

/* 1 high, -1 low, 0 none since the last sensor_trigger_set() with a handler */
static int alert_source(enum sensor_channel chan)
{
	struct sensor_value val;

	zassert_ok(sensor_attr_get(ads, chan,
				   (enum sensor_attribute)SENSOR_ATTR_ADS7142_ALERT_SOURCE, &val));
	return val.val1;
}

/* The emulator converts only when told to; real hardware converts continuously. */
static void convert(void)
{
#ifdef CONFIG_EMUL_ADS7142
	ads7142_emul_convert(ads_emul);
#endif
}

static void *auto_setup(void)
{
	zassert_true(device_is_ready(ads), "ADS7142 not ready");
	return NULL;
}

static void auto_before(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)sensor_trigger_set(ads, &thresh_trig, NULL);
	disable_in_handler = false;

	set_window(CHAN_CH0, 0, FULL_SCALE_UV);
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_HYSTERESIS, 0));
	if (ADS7142_DUAL) {
		set_window(CHAN_CH1, 0, FULL_SCALE_UV);
		zassert_ok(set_attr_uv(CHAN_CH1, SENSOR_ATTR_HYSTERESIS, 0));
	}

#ifdef CONFIG_EMUL_ADS7142
	ads7142_emul_set_input(ads_emul, 0, 0x800);
	ads7142_emul_set_input(ads_emul, 1, 0x800);
	ads7142_emul_clear_counters(ads_emul);
#endif

	k_sem_reset(&alert_sem);
	atomic_clear(&alert_count);
}

static void auto_after(void *fixture)
{
	ARG_UNUSED(fixture);
	(void)sensor_trigger_set(ads, &thresh_trig, NULL);
}

/*
 * Suite ads7142_autonomous: runs on the emulator and on real hardware.
 */

ZTEST(ads7142_autonomous, test_fetch_not_supported)
{
	zassert_equal(sensor_sample_fetch(ads), -ENOTSUP);
}

ZTEST(ads7142_autonomous, test_attr_out_of_range)
{
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, -100000), -EINVAL);
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, ADS7142_AVDD_UV), -EINVAL);
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_LOWER_THRESH, ADS7142_AVDD_UV), -EINVAL);
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, FULL_SCALE_UV));

	/* Hysteresis is 6 bit: 62 codes ok, 124 codes too large */
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_HYSTERESIS, 50000));
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_HYSTERESIS, 100000), -EINVAL);
}

ZTEST(ads7142_autonomous, test_attr_small_negative_rejected)
{
	/* -1 uV must not truncate to code 0 */
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_LOWER_THRESH, -1), -EINVAL);
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_HYSTERESIS, -1), -EINVAL);
}

ZTEST(ads7142_autonomous, test_attr_unsupported)
{
	zassert_equal(set_attr_uv(SENSOR_CHAN_ACCEL_X, SENSOR_ATTR_UPPER_THRESH, 1000000),
		      -ENOTSUP);
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_SAMPLING_FREQUENCY, 1000000), -ENOTSUP);
	if (!ADS7142_DUAL) {
		zassert_equal(set_attr_uv(CHAN_CH1, SENSOR_ATTR_UPPER_THRESH, 1000000), -ENOTSUP);
	}
}

ZTEST(ads7142_autonomous, test_trigger_type_unsupported)
{
	const struct sensor_trigger drdy = {
		.type = SENSOR_TRIG_DATA_READY,
		.chan = SENSOR_CHAN_VOLTAGE,
	};

	zassert_equal(sensor_trigger_set(ads, &drdy, alert_handler), -ENOTSUP);
}

ZTEST(ads7142_autonomous, test_no_alert_inside_window)
{
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));
	convert();
	zassert_equal(k_sem_take(&alert_sem, NO_ALERT_TIMEOUT), -EAGAIN, "unexpected alert");
}

ZTEST(ads7142_autonomous, test_forced_alert)
{
	set_window(CHAN_CH0, FORCE_LOW_UV, FULL_SCALE_UV);
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no alert (AIN0 below 3.2 V?)");
	zassert_equal(alert_source(CHAN_CH0), -1);

	/* CH0 is masked after its alert: no repeats while it stays below the window */
	convert();
	zassert_equal(k_sem_take(&alert_sem, NO_ALERT_TIMEOUT), -EAGAIN, "alert repeated");
	zassert_equal(atomic_get(&alert_count), 1);
}

ZTEST(ads7142_autonomous, test_attr_set_while_monitoring)
{
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));
	set_window(CHAN_CH0, FORCE_LOW_UV, FULL_SCALE_UV);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no alert after attr_set while running");
}

ZTEST(ads7142_autonomous, test_disable_stops_alerts)
{
	set_window(CHAN_CH0, FORCE_LOW_UV, FULL_SCALE_UV);
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, NULL));

	/* Let an alert that raced the disable drain */
	k_msleep(50);
	k_sem_reset(&alert_sem);

	convert();
	zassert_equal(k_sem_take(&alert_sem, NO_ALERT_TIMEOUT), -EAGAIN, "alert after disable");
}

ZTEST(ads7142_autonomous, test_attr_readback)
{
	/* 2.0 V -> 2482 = 0x9B2. On the chip the upper nibble of the MSB register is reserved. */
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, 2000000));
	zassert_equal(read_reg_raw(0x38), 0xB2);
	zassert_equal(read_reg_raw(0x39) & 0x0F, 0x09, "HTH_CH0_MSB 0x%02x", read_reg_raw(0x39));
}

ZTEST(ads7142_autonomous, test_hysteresis_readback)
{
	/* 50 mV -> 62 = 0x3E in DWC_HYS_CH0 (0x40). Bits 7-6 are reserved. */
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_HYSTERESIS, 50000));
	zassert_equal(read_reg_raw(0x40) & 0x3F, 0x3E, "DWC_HYS_CH0 0x%02x", read_reg_raw(0x40));

	if (ADS7142_DUAL) {
		/* 20 mV -> 24 = 0x18 in DWC_HYS_CH1 (0x41). */
		zassert_ok(set_attr_uv(CHAN_CH1, SENSOR_ATTR_HYSTERESIS, 20000));
		zassert_equal(read_reg_raw(0x41) & 0x3F, 0x18, "DWC_HYS_CH1 0x%02x",
			      read_reg_raw(0x41));

		/* The 1-byte write to CH0 must not spill into CH1 at the next address. */
		zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_HYSTERESIS, 10000));
		zassert_equal(read_reg_raw(0x40) & 0x3F, 0x0C, "DWC_HYS_CH0 0x%02x",
			      read_reg_raw(0x40));
		zassert_equal(read_reg_raw(0x41) & 0x3F, 0x18, "DWC_HYS_CH1 changed to 0x%02x",
			      read_reg_raw(0x41));
	}
}

ZTEST_SUITE(ads7142_autonomous, NULL, auto_setup, auto_before, auto_after, NULL);

/*
 * Suite ads7142_autonomous_emul: register level checks, emulator only.
 */
#ifdef CONFIG_EMUL_ADS7142

static struct ads7142_emul_counters init_cnt;
static uint8_t init_alert_chen;

/* Snapshot after driver init, before any test clears the counters or masks a channel */
static int snapshot_init_counters(void)
{
	ads7142_emul_get_counters(ads_emul, &init_cnt);
	init_alert_chen = emul_reg(ADS7142_EMUL_REG_ALERT_CHEN);
	return 0;
}
SYS_INIT(snapshot_init_counters, APPLICATION, 99);

static void *auto_emul_setup(void)
{
	zassert_true(device_is_ready(ads), "ADS7142 not ready");
	return NULL;
}

static void get_cnt(struct ads7142_emul_counters *cnt)
{
	ads7142_emul_get_counters(ads_emul, cnt);
}

ZTEST(ads7142_autonomous_emul, test_init_registers)
{
	zassert_equal(init_cnt.resets, 1, "soft reset count %u", init_cnt.resets);
	zassert_equal(init_cnt.offcals, 1, "offset calibration count %u", init_cnt.offcals);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_WKEY), 0x00, "reset key left unlocked");

	zassert_equal(emul_reg(ADS7142_EMUL_REG_OPMODE_SEL), ADS7142_EMUL_OPMODE_AUTONOMOUS);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_CHANNEL_INPUT_CFG), 0x03);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_AUTO_SEQ_CHEN), ALL_CHAN);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_OSC_SEL), 0x01, "low power oscillator");
	zassert_equal(emul_reg(ADS7142_EMUL_REG_NCLK_SEL), 18, "nCLK");
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DATA_BUFFER_OPMODE), ADS7142_EMUL_BUFFER_PRE_ALERT);
	zassert_equal(init_alert_chen, ALL_CHAN);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_ALERT_DWC_EN), 0x01);
}

ZTEST(ads7142_autonomous_emul, test_attr_register_bytes)
{
	/* 1.0 V -> 1241 = 0x4D9 */
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, 1000000));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH0_LSB), 0xD9);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH0_MSB), 0x04);

	/* 0.5 V -> 620 = 0x26C */
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_LOWER_THRESH, 500000));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_LTH_CH0_LSB), 0x6C);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_LTH_CH0_MSB), 0x02);

	/* 10 mV -> 12 = 0x0C */
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_HYSTERESIS, 10000));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HYS_CH0), 0x0C);

	/* SENSOR_CHAN_VOLTAGE is CH0: 2.0 V -> 2482 = 0x9B2 */
	zassert_ok(set_attr_uv(SENSOR_CHAN_VOLTAGE, SENSOR_ATTR_UPPER_THRESH, 2000000));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH0_LSB), 0xB2);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH0_MSB), 0x09);

	if (!ADS7142_DUAL) {
		return;
	}

	/* 3.0 V -> 3723 = 0xE8B */
	zassert_ok(set_attr_uv(CHAN_CH1, SENSOR_ATTR_UPPER_THRESH, 3000000));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH1_LSB), 0x8B);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH1_MSB), 0x0E);

	zassert_ok(set_attr_uv(CHAN_CH1, SENSOR_ATTR_LOWER_THRESH, 2000000));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_LTH_CH1_LSB), 0xB2);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_LTH_CH1_MSB), 0x09);

	/* 20 mV -> 24 = 0x18 */
	zassert_ok(set_attr_uv(CHAN_CH1, SENSOR_ATTR_HYSTERESIS, 20000));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HYS_CH1), 0x18);

	/* CH0 untouched by CH1 writes */
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH0_LSB), 0xB2);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HYS_CH0), 0x0C);
}

ZTEST(ads7142_autonomous_emul, test_attr_rejected_leaves_registers)
{
	struct ads7142_emul_counters cnt;
	uint8_t before[ADS7142_EMUL_REG_DWC_HYS_CH1 - ADS7142_EMUL_REG_DWC_HTH_CH0_LSB + 1];

	for (size_t i = 0; i < sizeof(before); i++) {
		before[i] = emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH0_LSB + i);
	}

	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, ADS7142_AVDD_UV), -EINVAL);
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_LOWER_THRESH, -100000), -EINVAL);
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_HYSTERESIS, 100000), -EINVAL);
	zassert_equal(set_attr_uv(CHAN_CH0, SENSOR_ATTR_SAMPLING_FREQUENCY, 0), -ENOTSUP);

	for (size_t i = 0; i < sizeof(before); i++) {
		zassert_equal(emul_reg(ADS7142_EMUL_REG_DWC_HTH_CH0_LSB + i), before[i],
			      "reg 0x%02x changed", ADS7142_EMUL_REG_DWC_HTH_CH0_LSB + i);
	}

	get_cnt(&cnt);
	zassert_equal(cnt.seq_starts + cnt.seq_aborts, 0, "rejected attr touched the sequence");
}

ZTEST(ads7142_autonomous_emul, test_attr_idle_keeps_sequence_stopped)
{
	struct ads7142_emul_counters cnt;

	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, 2000000));

	get_cnt(&cnt);
	zassert_equal(cnt.seq_starts, 0);
	zassert_equal(cnt.seq_aborts, 0);
	zassert_false(ads7142_emul_running(ads_emul));
}

ZTEST(ads7142_autonomous_emul, test_attr_while_monitoring_restarts)
{
	struct ads7142_emul_counters cnt;

	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));
	ads7142_emul_clear_counters(ads_emul);

	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, 2000000));

	get_cnt(&cnt);
	zassert_equal(cnt.seq_aborts, 1, "no abort before the write");
	zassert_equal(cnt.seq_starts, 1, "no restart after the write");
	zassert_true(ads7142_emul_running(ads_emul));
}

ZTEST(ads7142_autonomous_emul, test_trigger_set_starts_sequence)
{
	struct ads7142_emul_counters cnt;

	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));

	get_cnt(&cnt);
	zassert_equal(cnt.seq_starts, 1);
	zassert_true(ads7142_emul_running(ads_emul));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_ALERT_LOW_FLAGS), 0);
	zassert_equal(emul_reg(ADS7142_EMUL_REG_ALERT_HIGH_FLAGS), 0);

	zassert_ok(sensor_trigger_set(ads, &thresh_trig, NULL));
	zassert_false(ads7142_emul_running(ads_emul), "disable did not abort");
}

/*
 * After an alert: flags cleared and ALERT released. Tripped channels are masked in
 * ALERT_CHEN, the sequence is restarted only while a channel is left to monitor.
 * Reading ALERT_SOURCE first waits for the worker (it takes the driver lock).
 */
static void check_after_alert(uint8_t tripped)
{
	uint8_t active = ALL_CHAN & ~tripped;

	(void)alert_source(CHAN_CH0);

	zassert_equal(emul_reg(ADS7142_EMUL_REG_ALERT_LOW_FLAGS), 0, "low flags not cleared");
	zassert_equal(emul_reg(ADS7142_EMUL_REG_ALERT_HIGH_FLAGS), 0, "high flags not cleared");
	zassert_false(ads7142_emul_alert_active(ads_emul), "ALERT still asserted");

	if (active != 0) {
		zassert_equal(emul_reg(ADS7142_EMUL_REG_ALERT_CHEN), active,
			      "ALERT_CHEN 0x%02x, expected 0x%02x",
			      emul_reg(ADS7142_EMUL_REG_ALERT_CHEN), active);
		zassert_true(ads7142_emul_running(ads_emul), "sequence not restarted");
	} else {
		zassert_false(ads7142_emul_running(ads_emul), "restarted, all channels tripped");
	}
}

/* Window on CH0 (and CH1), monitoring started, CH0 driven above its window */
static void trip_ch0_high(void)
{
	set_window(CHAN_CH0, 500000, 2000000);
	if (ADS7142_DUAL) {
		set_window(CHAN_CH1, 500000, 2000000);
	}
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));

	set_input_uv(0, 2500000);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no CH0 alert");
	check_after_alert(BIT(0));
}

ZTEST(ads7142_autonomous_emul, test_alert_high)
{
	set_window(CHAN_CH0, 500000, 2000000);
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));

	set_input_uv(0, 1000000);
	convert();
	zassert_equal(k_sem_take(&alert_sem, NO_ALERT_TIMEOUT), -EAGAIN, "alert inside window");

	set_input_uv(0, 2500000);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no high alert");
	zassert_equal(atomic_get(&alert_count), 1);
	zassert_equal(alert_source(CHAN_CH0), 1);
	check_after_alert(BIT(0));

	/* CH0 stays masked until the next trigger_set(): a second excursion is quiet */
	set_input_uv(0, 1000000);
	convert();
	set_input_uv(0, 2500000);
	convert();
	zassert_equal(k_sem_take(&alert_sem, NO_ALERT_TIMEOUT), -EAGAIN,
		      "masked channel alerted again");
	zassert_equal(atomic_get(&alert_count), 1);
}

ZTEST(ads7142_autonomous_emul, test_alert_low)
{
	set_window(CHAN_CH0, 500000, 2000000);
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));

	set_input_uv(0, 200000);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no low alert");
	zassert_equal(atomic_get(&alert_count), 1);
	zassert_equal(alert_source(CHAN_CH0), -1);
	check_after_alert(BIT(0));
}

ZTEST(ads7142_autonomous_emul, test_alert_ch1)
{
	if (!ADS7142_DUAL) {
		ztest_test_skip();
	}

	set_window(CHAN_CH1, 500000, 2000000);
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));

	set_input_uv(1, 100000);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no CH1 alert");
	zassert_equal(alert_source(CHAN_CH1), -1);
	zassert_equal(alert_source(CHAN_CH0), 0);
	check_after_alert(BIT(1));
}

ZTEST(ads7142_autonomous_emul, test_masked_ch0_does_not_hide_ch1)
{
	if (!ADS7142_DUAL) {
		ztest_test_skip();
	}

	trip_ch0_high();

	/* CH0 stays above its window, the sequence keeps running without alerts */
	convert();
	zassert_equal(k_sem_take(&alert_sem, NO_ALERT_TIMEOUT), -EAGAIN,
		      "masked CH0 alerted again");

	set_input_uv(1, 100000);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "CH1 alert hidden by CH0");
	zassert_equal(atomic_get(&alert_count), 2);

	/* ALERT_SOURCE is sticky: CH0 still reports its earlier trip */
	zassert_equal(alert_source(CHAN_CH0), 1);
	zassert_equal(alert_source(CHAN_CH1), -1);
	check_after_alert(BIT(0) | BIT(1));
}

ZTEST(ads7142_autonomous_emul, test_simultaneous_alert)
{
	set_window(CHAN_CH0, 500000, 2000000);
	if (ADS7142_DUAL) {
		set_window(CHAN_CH1, 500000, 2000000);
		set_input_uv(1, 100000);
	}
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));

	set_input_uv(0, 2500000);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no alert");
	zassert_equal(alert_source(CHAN_CH0), 1);
	if (ADS7142_DUAL) {
		zassert_equal(alert_source(CHAN_CH1), -1);
	}
	check_after_alert(ALL_CHAN);

	/* One alert for both channels, then quiet */
	convert();
	zassert_equal(k_sem_take(&alert_sem, NO_ALERT_TIMEOUT), -EAGAIN);
	zassert_equal(atomic_get(&alert_count), 1);
}

ZTEST(ads7142_autonomous_emul, test_trigger_set_rearms_tripped)
{
	trip_ch0_high();

	/* Restart: all comparators enabled again, previous alert forgotten */
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_ALERT_CHEN), ALL_CHAN, "not unmasked");
	zassert_equal(alert_source(CHAN_CH0), 0, "ALERT_SOURCE not reset by restart");

	/* CH0 is still above its window: it alerts again */
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no alert after re-arm");
	zassert_equal(atomic_get(&alert_count), 2);
	zassert_equal(alert_source(CHAN_CH0), 1);
}

ZTEST(ads7142_autonomous_emul, test_alert_source_kept_after_stop)
{
	trip_ch0_high();

	zassert_ok(sensor_trigger_set(ads, &thresh_trig, NULL));
	zassert_equal(alert_source(CHAN_CH0), 1, "ALERT_SOURCE cleared by stop");
}

ZTEST(ads7142_autonomous_emul, test_attr_partly_tripped_restarts)
{
	struct ads7142_emul_counters cnt;

	if (!ADS7142_DUAL) {
		ztest_test_skip();
	}

	trip_ch0_high();
	ads7142_emul_clear_counters(ads_emul);

	zassert_ok(set_attr_uv(CHAN_CH1, SENSOR_ATTR_UPPER_THRESH, 3000000));

	get_cnt(&cnt);
	zassert_equal(cnt.seq_aborts, 1, "no abort before the write");
	zassert_equal(cnt.seq_starts, 1, "CH1 left to monitor, but no restart");
	zassert_true(ads7142_emul_running(ads_emul));
	zassert_equal(emul_reg(ADS7142_EMUL_REG_ALERT_CHEN), BIT(1), "mask lost by attr_set");
}

ZTEST(ads7142_autonomous_emul, test_attr_all_tripped_no_restart)
{
	struct ads7142_emul_counters cnt;

	set_window(CHAN_CH0, 500000, 2000000);
	if (ADS7142_DUAL) {
		set_window(CHAN_CH1, 500000, 2000000);
		set_input_uv(1, 100000);
	}
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));
	set_input_uv(0, 2500000);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "no alert");
	check_after_alert(ALL_CHAN);
	ads7142_emul_clear_counters(ads_emul);

	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, 3000000));

	get_cnt(&cnt);
	zassert_equal(cnt.seq_aborts, 1, "halted chip not aborted before the write");
	zassert_equal(cnt.seq_starts, 0, "restarted with all channels tripped");
	zassert_false(ads7142_emul_running(ads_emul));
}

/*
 * An alert the worker has not processed yet must survive an attribute change:
 * restarting the sequence (SEQ_START) would reset the pre-alert buffer.
 */
ZTEST(ads7142_autonomous_emul, test_attr_set_with_pending_alert)
{
	int prio = k_thread_priority_get(k_current_get());

	set_window(CHAN_CH0, 500000, 2000000);
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));

	/* Cooperative and above the worker: the alert stays pending until we block */
	k_thread_priority_set(k_current_get(), K_PRIO_COOP(0));

	set_input_uv(0, 2500000);
	convert(); /* ALERT active, worker queued but not run yet */
	zassert_ok(set_attr_uv(CHAN_CH0, SENSOR_ATTR_UPPER_THRESH, 2200000));
	zassert_false(ads7142_emul_running(ads_emul),
		      "attr_set restarted the sequence over a pending alert");

	k_thread_priority_set(k_current_get(), prio);

	/* Now the worker runs: the alert still arrives with its source */
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT), "pending alert lost");
	zassert_equal(alert_source(CHAN_CH0), 1);
	zassert_equal(atomic_get(&alert_count), 1);
}

ZTEST(ads7142_autonomous_emul, test_disable_from_handler)
{
	disable_in_handler = true;
	set_window(CHAN_CH0, 500000, 2000000);
	zassert_ok(sensor_trigger_set(ads, &thresh_trig, alert_handler));

	set_input_uv(0, 2500000);
	convert();
	zassert_ok(k_sem_take(&alert_sem, ALERT_TIMEOUT));
	k_msleep(10);

	zassert_false(ads7142_emul_running(ads_emul), "restarted after disable in handler");
	zassert_false(ads7142_emul_alert_active(ads_emul), "flags not cleared");

	convert();
	zassert_equal(k_sem_take(&alert_sem, NO_ALERT_TIMEOUT), -EAGAIN);
	zassert_equal(atomic_get(&alert_count), 1);
}

ZTEST_SUITE(ads7142_autonomous_emul, NULL, auto_emul_setup, auto_before, auto_after, NULL);

#endif /* CONFIG_EMUL_ADS7142 */
#endif /* CONFIG_ADS7142_MODE_AUTONOMOUS */
