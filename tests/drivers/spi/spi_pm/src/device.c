/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/ztest.h>

#include "spi_pm.h"

const struct spi_dt_spec spi_pm_target = SPI_DT_SPEC_GET(SPI_PM_TARGET, SPI_PM_OP);

void spi_pm_check_reply(const uint8_t *rx)
{
	static const uint8_t expected[] = DT_PROP(SPI_PM_TARGET, jedec_id);

	zassert_mem_equal(&rx[1], expected, sizeof(expected));
}

void spi_pm_check_transfer(const struct spi_dt_spec *target)
{
	uint8_t tx[SPI_PM_LEN] = {SPI_PM_RDID};
	uint8_t rx[SPI_PM_LEN] = {0};
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf rx_buf = {.buf = rx, .len = sizeof(rx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};

	zassert_ok(spi_transceive_dt(target, &tx_set, &rx_set));
	spi_pm_check_reply(rx);
}

#ifdef CONFIG_PM_DEVICE
static void check_state(enum pm_device_state expected)
{
	enum pm_device_state state;

	zassert_ok(pm_device_state_get(spi_pm_target.bus, &state));
	zassert_equal(state, expected);
}
#endif

#ifdef CONFIG_TEST_SPI_PM_RUNTIME
ZTEST(spi_pm, test_runtime_pm)
{
	const struct device *bus = spi_pm_target.bus;

	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE)) {
		zassert_true(pm_device_runtime_is_enabled(bus));
	} else {
		spi_pm_check_transfer(&spi_pm_target);
		zassert_ok(pm_device_runtime_enable(bus));
	}
	check_state(PM_DEVICE_STATE_SUSPENDED);

	spi_pm_check_transfer(&spi_pm_target);
	zassert_equal(pm_device_runtime_usage(bus), 0);

	for (int i = 0; i < 2; i++) {
		zassert_ok(pm_device_runtime_get(bus));
		zassert_equal(pm_device_runtime_usage(bus), 1);
		check_state(PM_DEVICE_STATE_ACTIVE);
		spi_pm_check_transfer(&spi_pm_target);
		zassert_ok(pm_device_runtime_put(bus));
		zassert_equal(pm_device_runtime_usage(bus), 0);
		check_state(PM_DEVICE_STATE_SUSPENDED);
	}

	zassert_ok(pm_device_runtime_disable(bus));
	check_state(PM_DEVICE_STATE_ACTIVE);
}
#elif defined(CONFIG_PM_DEVICE)
ZTEST(spi_pm, test_suspend_resume)
{
	const struct device *bus = spi_pm_target.bus;

	spi_pm_check_transfer(&spi_pm_target);
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND));
	check_state(PM_DEVICE_STATE_SUSPENDED);
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_RESUME));
	check_state(PM_DEVICE_STATE_ACTIVE);
	spi_pm_check_transfer(&spi_pm_target);
}
#else
ZTEST(spi_pm, test_transfer_without_pm)
{
	spi_pm_check_transfer(&spi_pm_target);
}
#endif

static void *setup(void)
{
	zassert_true(spi_is_ready_dt(&spi_pm_target));
#ifdef CONFIG_FLASH
	zassert_true(device_is_ready(DEVICE_DT_GET(SPI_PM_TARGET)));
#else
	/* This part can wake from deep power-down on a chip-select pulse. */
	uint8_t command = SPI_PM_RDID;
	const struct spi_buf tx_buf = {.buf = &command, .len = sizeof(command)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};

	zassert_ok(spi_write_dt(&spi_pm_target, &tx_set));
	k_busy_wait(DIV_ROUND_UP(DT_PROP_BY_IDX(SPI_PM_TARGET, dpd_wakeup_sequence, 2),
				NSEC_PER_USEC));
#endif
	return NULL;
}

static void after(void *fixture)
{
	const struct device *bus = spi_pm_target.bus;
	enum pm_device_state state;

	ARG_UNUSED(fixture);

	if (pm_device_runtime_is_enabled(bus)) {
		if (pm_device_runtime_usage(bus) == 1) {
			zexpect_ok(pm_device_runtime_put(bus));
		}
		zexpect_ok(pm_device_runtime_disable(bus));
	} else if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		zassert_ok(pm_device_state_get(bus, &state));
		if (state == PM_DEVICE_STATE_OFF) {
			zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_TURN_ON));
		}
		if (state != PM_DEVICE_STATE_ACTIVE) {
			zexpect_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_RESUME));
		}
	}
}

ZTEST_SUITE(spi_pm, NULL, setup, NULL, after, NULL);
