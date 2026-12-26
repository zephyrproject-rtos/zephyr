/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/fuel_gauge.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "bq27220.h"
#include "emul_bq27220.h"

#define BQ27220_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(ti_bq27220)

struct bq27220_fixture {
	const struct device *dev;
	const struct emul *emulator;
};

static void *bq27220_setup(void)
{
	static struct bq27220_fixture fixture;

	fixture.dev = DEVICE_DT_GET(BQ27220_NODE);
	fixture.emulator = EMUL_DT_GET(BQ27220_NODE);

	zassume_true(device_is_ready(fixture.dev), "Fuel gauge not ready");

	return &fixture;
}

ZTEST_F(bq27220, test_init_checks_device_number)
{
	const struct device *dev = fixture->dev;

	bq27220_emul_set_device_number(fixture->emulator, 0x0320);
	zassert_equal(dev->ops.init(dev), -ENODEV);

	bq27220_emul_set_device_number(fixture->emulator, BQ27220_DEVICE_NUMBER);
	zassert_ok(dev->ops.init(dev));
}

ZTEST_F(bq27220, test_init_waits_for_subcommand)
{
	const struct device *dev = fixture->dev;

	/* Only DEVICE_NUMBER runs, the design capacity is already set */
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_DESIGN_CAPACITY, 2100);

	/* The response of the previous subcommand is still there for a few polls */
	bq27220_emul_set_subcmd_delay(fixture->emulator, 5);
	zassert_ok(dev->ops.init(dev));

	/* The gauge never executes it and still holds the response of FW_VERSION */
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_MAC, 0x0002);
	bq27220_emul_set_subcmd_delay(fixture->emulator, UINT_MAX);
	zassert_equal(dev->ops.init(dev), -ETIMEDOUT);
}

ZTEST_F(bq27220, test_init_sets_design_capacity)
{
	const struct device *dev = fixture->dev;
	uint16_t status;

	/* The emulator starts with the ROM defaults of 3000 mAh */
	zassert_ok(dev->ops.init(dev));
	zassert_equal(bq27220_emul_get_dm_writes(fixture->emulator), 1);
	zassert_equal(bq27220_emul_get_reg16(fixture->emulator, BQ27220_DESIGN_CAPACITY), 2100);
	zassert_equal(bq27220_emul_get_reg16(fixture->emulator, BQ27220_FULL_CHARGE_CAPACITY),
		      2100);

	status = bq27220_emul_get_reg16(fixture->emulator, BQ27220_OPERATION_STATUS);
	zassert_equal(status & BQ27220_OPERATION_STATUS_CFGUPDATE, 0, "Still in CONFIG UPDATE");
}

ZTEST_F(bq27220, test_init_waits_for_block_read)
{
	const struct device *dev = fixture->dev;

	/* The block read started by the address would overwrite data written too early */
	bq27220_emul_set_subcmd_delay(fixture->emulator, 3);
	zassert_ok(dev->ops.init(dev));
	zassert_equal(bq27220_emul_get_dm_writes(fixture->emulator), 1);
	zassert_equal(bq27220_emul_get_reg16(fixture->emulator, BQ27220_DESIGN_CAPACITY), 2100);
}

ZTEST_F(bq27220, test_init_keeps_matching_design_capacity)
{
	const struct device *dev = fixture->dev;

	/* A learned full charge capacity must not be overwritten */
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_DESIGN_CAPACITY, 2100);
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_FULL_CHARGE_CAPACITY, 1980);
	zassert_ok(dev->ops.init(dev));
	zassert_equal(bq27220_emul_get_dm_writes(fixture->emulator), 0);
	zassert_equal(bq27220_emul_get_reg16(fixture->emulator, BQ27220_FULL_CHARGE_CAPACITY),
		      1980);
}

ZTEST_F(bq27220, test_init_leaves_sealed_gauge)
{
	const struct device *dev = fixture->dev;

	bq27220_emul_set_sealed(fixture->emulator, true);
	zassert_ok(dev->ops.init(dev));
	zassert_equal(bq27220_emul_get_dm_writes(fixture->emulator), 0);
	zassert_equal(bq27220_emul_get_reg16(fixture->emulator, BQ27220_DESIGN_CAPACITY), 3000);
}

ZTEST_F(bq27220, test_voltage_and_temperature)
{
	union fuel_gauge_prop_val val;

	bq27220_emul_set_reg16(fixture->emulator, BQ27220_VOLTAGE, 3912);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_VOLTAGE_UV, &val));
	zassert_equal(val.voltage_uv, 3912000);

	/* 25.0 degC */
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_TEMPERATURE, 2982);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_TEMPERATURE_DK, &val));
	zassert_equal(val.temperature_dk, 2982);
}

ZTEST_F(bq27220, test_current_is_signed)
{
	union fuel_gauge_prop_val val;

	/* Discharging at 150 mA */
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_CURRENT, (uint16_t)-150);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_CURRENT_UA, &val));
	zassert_equal(val.current_ua, -150000);

	/* Charging at 1 A on average */
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_AVERAGE_CURRENT, 1000);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_AVG_CURRENT_UA, &val));
	zassert_equal(val.avg_current_ua, 1000000);
}

ZTEST_F(bq27220, test_capacity)
{
	union fuel_gauge_prop_val val;

	bq27220_emul_set_reg16(fixture->emulator, BQ27220_REMAINING_CAPACITY, 1234);
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_FULL_CHARGE_CAPACITY, 2050);
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_DESIGN_CAPACITY, 2100);
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_STATE_OF_CHARGE, 61);
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_STATE_OF_HEALTH, 98);
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_CYCLE_COUNT, 42);

	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_REMAINING_CAPACITY_UAH, &val));
	zassert_equal(val.remaining_capacity_uah, 1234000);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH, &val));
	zassert_equal(val.full_charge_capacity_uah, 2050000);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_DESIGN_CAPACITY, &val));
	zassert_equal(val.design_cap, 2100);
	zassert_ok(
		fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT, &val));
	zassert_equal(val.relative_state_of_charge_pct, 61);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_STATE_OF_HEALTH, &val));
	zassert_equal(val.state_of_health, 98);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_CYCLE_COUNT, &val));
	zassert_equal(val.cycle_count, 42);
}

ZTEST_F(bq27220, test_runtime)
{
	union fuel_gauge_prop_val val;

	bq27220_emul_set_reg16(fixture->emulator, BQ27220_TIME_TO_EMPTY, 480);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_RUNTIME_TO_EMPTY_MINS, &val));
	zassert_equal(val.runtime_to_empty_mins, 480);

	/* 65535 means that the battery is not being charged */
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_TIME_TO_FULL, 65535);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_RUNTIME_TO_FULL_MINS, &val));
	zassert_equal(val.runtime_to_full_mins, 65535);
}

ZTEST_F(bq27220, test_charging_request)
{
	union fuel_gauge_prop_val val;

	bq27220_emul_set_reg16(fixture->emulator, BQ27220_CHARGING_VOLTAGE, 4200);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_CHARGE_VOLTAGE_UV, &val));
	zassert_equal(val.chg_voltage_uv, 4200000);

	bq27220_emul_set_reg16(fixture->emulator, BQ27220_CHARGING_CURRENT, 1050);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_CHARGE_CURRENT_UA, &val));
	zassert_equal(val.chg_current_ua, 1050000);
}

ZTEST_F(bq27220, test_status_and_presence)
{
	union fuel_gauge_prop_val val;

	/* DSG and FD set, battery not present */
	bq27220_emul_set_reg16(fixture->emulator, BQ27220_BATTERY_STATUS, 0x8001);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_STATUS, &val));
	zassert_equal(val.fg_status, 0x8001);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_PRESENT_STATE, &val));
	zassert_false(val.present_state);

	bq27220_emul_set_reg16(fixture->emulator, BQ27220_BATTERY_STATUS,
			       0x8001 | BQ27220_BATTERY_STATUS_BATTPRES);
	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_PRESENT_STATE, &val));
	zassert_true(val.present_state);
}

ZTEST_F(bq27220, test_at_rate)
{
	union fuel_gauge_prop_val val = {.sbs_at_rate = -500};

	zassert_ok(fuel_gauge_set_prop(fixture->dev, FUEL_GAUGE_SBS_ATRATE, val));
	zassert_equal((int16_t)bq27220_emul_get_reg16(fixture->emulator, BQ27220_AT_RATE), -500);

	zassert_ok(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_SBS_ATRATE, &val));
	zassert_equal(val.sbs_at_rate, -500);

	bq27220_emul_set_reg16(fixture->emulator, BQ27220_AT_RATE_TIME_TO_EMPTY, 252);
	zassert_ok(
		fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY_MINS, &val));
	zassert_equal(val.sbs_at_rate_time_to_empty_mins, 252);
}

ZTEST_F(bq27220, test_unsupported)
{
	union fuel_gauge_prop_val val = {0};

	zassert_equal(fuel_gauge_get_prop(fixture->dev, FUEL_GAUGE_SBS_MODE, &val), -ENOTSUP);
	zassert_equal(fuel_gauge_set_prop(fixture->dev, FUEL_GAUGE_CYCLE_COUNT, val), -ENOTSUP);
}

ZTEST_SUITE(bq27220, NULL, bq27220_setup, NULL, NULL, NULL);
