/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/fuel_gauge.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_assert.h>

struct bq40z50_fixture {
	const struct device *dev;
	const struct fuel_gauge_driver_api *api;
};

static void *bq40z50_setup(void)
{
	static ZTEST_DMEM struct bq40z50_fixture fixture;

	fixture.dev = DEVICE_DT_GET_ANY(ti_bq40z50);
	k_object_access_all_grant(fixture.dev);

	zassert_true(device_is_ready(fixture.dev), "Fuel Gauge not found");

	return &fixture;
}

ZTEST_USER_F(bq40z50, test_get_some_props_failed_returns_bad_status)
{
	fuel_gauge_prop_t props[] = {
		/* First invalid property */
		FUEL_GAUGE_PROP_MAX,
		/* Second invalid property */
		FUEL_GAUGE_PROP_MAX,
		/* Valid property */
		FUEL_GAUGE_VOLTAGE_UV,
	};
	union fuel_gauge_prop_val vals[ARRAY_SIZE(props)];

	int ret = fuel_gauge_get_props(fixture->dev, props, vals, ARRAY_SIZE(props));

	zassert_equal(ret, -ENOTSUP, "Getting bad property has a good status.");
}

ZTEST_USER_F(bq40z50, test_get_buffer_prop)
{
	int ret;

	{
		struct sbs_gauge_manufacturer_name mfg_name;

		ret = fuel_gauge_get_buffer_prop(fixture->dev, FUEL_GAUGE_MANUFACTURER_NAME,
						 &mfg_name, sizeof(mfg_name));
		zassert_ok(ret);
#if CONFIG_EMUL
		/* Only test for fixed values in emulation since the real device might be */
		/* reprogrammed and respond with different values */
		zassert_equal(sizeof("Texas Inst.") - 1, mfg_name.manufacturer_name_length);
		zassert_mem_equal(mfg_name.manufacturer_name, "Texas Inst.",
				  mfg_name.manufacturer_name_length,
				  "mfg_name.manufacturer_name='%s'", mfg_name.manufacturer_name);
#endif
	}
	{
		struct sbs_gauge_device_name dev_name;

		ret = fuel_gauge_get_buffer_prop(fixture->dev, FUEL_GAUGE_DEVICE_NAME, &dev_name,
						 sizeof(dev_name));
		zassert_ok(ret);
#if CONFIG_EMUL
		/* Only test for fixed values in emulation since the real device might be */
		/* reprogrammed and respond with different values */
		zassert_equal(sizeof("bq40z50") - 1, dev_name.device_name_length);
		zassert_mem_equal(dev_name.device_name, "bq40z50", dev_name.device_name_length);
#endif
	}
	{
		struct sbs_gauge_device_chemistry device_chemistry;

		ret = fuel_gauge_get_buffer_prop(fixture->dev, FUEL_GAUGE_DEVICE_CHEMISTRY,
						 &device_chemistry, sizeof(device_chemistry));
		zassert_ok(ret);
#if CONFIG_EMUL
		/* Only test for fixed values in emulation since the real device might be */
		/* reprogrammed and respond with different values */
		zassert_equal(sizeof("LION") - 1, device_chemistry.device_chemistry_length);
		zassert_mem_equal(device_chemistry.device_chemistry, "LION",
				  device_chemistry.device_chemistry_length);
#endif
	}
}

ZTEST_USER_F(bq40z50, test_get_props__returns_ok)
{
	/* Validate what props are supported by the driver */

	fuel_gauge_prop_t props[] = {
		FUEL_GAUGE_AVG_CURRENT_UA,
		FUEL_GAUGE_CURRENT_UA,
		FUEL_GAUGE_CHARGE_CUTOFF,
		FUEL_GAUGE_CYCLE_COUNT,
		FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH,
		FUEL_GAUGE_REMAINING_CAPACITY_UAH,
		FUEL_GAUGE_RUNTIME_TO_EMPTY_MINS,
		FUEL_GAUGE_SBS_MFR_ACCESS,
		FUEL_GAUGE_ABSOLUTE_STATE_OF_CHARGE_PCT,
		FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT,
		FUEL_GAUGE_TEMPERATURE_DK,
		FUEL_GAUGE_VOLTAGE_UV,
		FUEL_GAUGE_SBS_MODE,
		FUEL_GAUGE_CHARGE_CURRENT_UA,
		FUEL_GAUGE_CHARGE_VOLTAGE_UV,
		FUEL_GAUGE_STATUS,
		FUEL_GAUGE_DESIGN_CAPACITY_MAH,
		FUEL_GAUGE_DESIGN_VOLTAGE_MV,
		FUEL_GAUGE_SBS_ATRATE,
		FUEL_GAUGE_SBS_ATRATE_TIME_TO_FULL_MINS,
		FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY_MINS,
		FUEL_GAUGE_SBS_ATRATE_OK,
		FUEL_GAUGE_SBS_REMAINING_CAPACITY_ALARM,
		FUEL_GAUGE_SBS_REMAINING_TIME_ALARM_MINS,
		FUEL_GAUGE_STATE_OF_HEALTH,
	};

	union fuel_gauge_prop_val vals[ARRAY_SIZE(props)];

	zassert_ok(fuel_gauge_get_props(fixture->dev, props, vals, ARRAY_SIZE(props)));
	/* Check properties for valid ranges */
#if CONFIG_EMUL
	zassert_equal(vals[0].avg_current_ua, 1 * 1000);
	zassert_equal(vals[1].current_ua, 1 * 1000);
	/* Not testing props[2]. This is the charger cutoff and has a boolean.*/
	zassert_equal(vals[3].cycle_count, 1);
	zassert_equal(vals[4].full_charge_capacity_uah, 1 * 1000);
	zassert_equal(vals[5].remaining_capacity_uah, 1 * 1000);
	zassert_equal(vals[6].runtime_to_empty_mins, 65535);
	/* Not testing props[7]. This is the manufacturer access and has only status bits */
	zassert_equal(vals[8].absolute_state_of_charge_pct, 100);
	zassert_equal(vals[9].relative_state_of_charge_pct, 100);
	zassert_equal(vals[10].temperature_dk, 2980);
	zassert_equal(vals[11].voltage_uv, 1 * 1000);
	zassert_equal(vals[12].sbs_mode, 0);
	zassert_equal(vals[13].chg_current_ua, 1 * 1000);
	zassert_equal(vals[14].chg_voltage_uv, 1 * 1000);
	/* Not testing props[15]. This property is the status and only has only status bits */
	zassert_equal(vals[16].design_cap_mah, 1);
	zassert_equal(vals[17].design_volt_mv, 14400);
	zassert_equal(vals[18].sbs_at_rate, 0);
	zassert_equal(vals[19].sbs_at_rate_time_to_full_mins, 65535);
	zassert_equal(vals[20].sbs_at_rate_time_to_empty_mins, 65535);
	zassert_equal(vals[21].sbs_at_rate_ok, 0);
	zassert_equal(vals[22].sbs_remaining_capacity_alarm, 300);
	zassert_equal(vals[23].sbs_remaining_time_alarm_mins, 10);
	zassert_equal(vals[24].state_of_health, 100);
#else
	/* When having a real device, check for the valid ranges */
	zassert_between_inclusive(vals[0].avg_current_ua, -32767 * 1000, 32768 * 1000);
	zassert_between_inclusive(vals[1].current_ua, -32767 * 1000, 32768 * 1000);
	/* Not testing props[2]. This is the charger cutoff and has a boolean.*/
	zassert_between_inclusive(vals[3].cycle_count, 0, 65535);
	zassert_between_inclusive(vals[4].full_charge_capacity_uah, 0, 65535 * 1000);
	zassert_between_inclusive(vals[5].remaining_capacity_uah, 0, 65535 * 1000);
	zassert_between_inclusive(vals[6].runtime_to_empty_mins, 0, 65535);
	/* Not testing props[7]. This is the manufacturer access and has only status bits */
	zassert_between_inclusive(vals[8].absolute_state_of_charge_pct, 0, 100);
	zassert_between_inclusive(vals[9].relative_state_of_charge_pct, 0, 100);
	zassert_between_inclusive(vals[10].temperature_dk, 0, 65535);
	zassert_between_inclusive(vals[11].voltage_uv, 0, 65535 * 1000);
	zassert_between_inclusive(vals[12].sbs_mode, 0, 65535 * 1000);
	zassert_between_inclusive(vals[13].chg_current_ua, 0, 65535 * 1000);
	zassert_between_inclusive(vals[14].chg_voltage_uv, 0, 65535 * 1000);
	/* Not testing props[15]. This property is the status and only has only status bits */
	zassert_between_inclusive(vals[16].design_cap_mah, 0, 65535);
	zassert_between_inclusive(vals[17].design_volt_mv, 0, 18000);
	zassert_between_inclusive(vals[18].sbs_at_rate, -32768, 32767);
	zassert_between_inclusive(vals[19].sbs_at_rate_time_to_full_mins, 0, 65535);
	zassert_between_inclusive(vals[20].sbs_at_rate_time_to_empty_mins, 0, 65535);
	/* Not testing props[21]. This is the sbs_at_rate_ok property and has a boolean.*/
	zassert_between_inclusive(vals[22].sbs_remaining_capacity_alarm, 0, 1000);
	zassert_between_inclusive(vals[23].sbs_remaining_time_alarm_mins, 0, 30);
	zassert_between_inclusive(vals[24].state_of_health, 0, 100);
#endif
}

#ifdef CONFIG_EMUL
ZTEST_USER_F(bq40z50, test_capacity_modes)
{
	const fuel_gauge_prop_t charge[] = {
		FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH,
		FUEL_GAUGE_REMAINING_CAPACITY_UAH,
		FUEL_GAUGE_DESIGN_CAPACITY_MAH,
	};
	const fuel_gauge_prop_t energy[] = {
		FUEL_GAUGE_FULL_ENERGY_10_UWH,
		FUEL_GAUGE_REMAINING_ENERGY_10_UWH,
		FUEL_GAUGE_DESIGN_ENERGY_10_UWH,
	};
	union fuel_gauge_prop_val original_mode;
	union fuel_gauge_prop_val mode = {.sbs_mode = BIT(0)};
	union fuel_gauge_prop_val caps[ARRAY_SIZE(charge)];
	union fuel_gauge_prop_val val;
	const struct device *dev = fixture->dev;

	zassert_ok(fuel_gauge_get_prop(dev, FUEL_GAUGE_SBS_MODE, &original_mode));
	zassert_ok(fuel_gauge_set_prop(dev, FUEL_GAUGE_SBS_MODE, mode));
	zassert_ok(fuel_gauge_get_props(dev, charge, caps, ARRAY_SIZE(charge)));
	zassert_equal(caps[0].full_charge_capacity_uah, 1000U);
	zassert_equal(caps[1].remaining_capacity_uah, 1000U);
	zassert_equal(caps[2].design_cap_mah, 1U);
	for (size_t i = 0; i < ARRAY_SIZE(energy); i++) {
		zassert_equal(fuel_gauge_get_prop(dev, energy[i], &val), -ENODATA);
	}
	zassert_ok(fuel_gauge_get_prop(dev, FUEL_GAUGE_SBS_MODE, &val));
	zassert_equal(val.sbs_mode, mode.sbs_mode);

	mode.sbs_mode |= BIT(15);
	zassert_ok(fuel_gauge_set_prop(dev, FUEL_GAUGE_SBS_MODE, mode));
	zassert_ok(fuel_gauge_get_props(dev, energy, caps, ARRAY_SIZE(energy)));
	zassert_equal(caps[0].full_energy_10_uwh, 1000U);
	zassert_equal(caps[1].remaining_energy_10_uwh, 1000U);
	zassert_equal(caps[2].design_energy_10_uwh, 1000U);
	for (size_t i = 0; i < ARRAY_SIZE(charge); i++) {
		zassert_equal(fuel_gauge_get_prop(dev, charge[i], &val), -ENODATA);
	}
	zassert_ok(fuel_gauge_get_prop(dev, FUEL_GAUGE_SBS_MODE, &val));
	zassert_equal(val.sbs_mode, mode.sbs_mode);
	zassert_ok(fuel_gauge_set_prop(dev, FUEL_GAUGE_SBS_MODE, original_mode));
}
#endif

ZTEST_SUITE(bq40z50, NULL, bq40z50_setup, NULL, NULL, NULL);
