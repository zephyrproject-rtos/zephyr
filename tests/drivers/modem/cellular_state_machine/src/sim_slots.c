/*
 * Copyright (c) 2026 Pedro Ramos
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_helpers.h"

#include <zephyr/device.h>
#include <zephyr/drivers/cellular.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/modem/modem_cellular.h>
#include <zephyr/ztest.h>

/*
 * Initialize the driver and select SIM slot 1 before the resume runs, while the driver is
 * still idle as at boot. This is where a driver kept suspended by runtime PM stays.
 */
static int select_sim_at_boot(const struct device *dev)
{
	int ret;

	modem_reset_state(dev);

	k_sched_lock();
	zassert_ok(modem_cellular_init(dev), "failed to reinitialize %s", dev->name);
	ret = cellular_select_sim(dev, 1);
	k_sched_unlock();

	return ret;
}

/* A modem that starts with its supply runs at boot: its SIM lines are not switched */
ZTEST(modem_cellular_sim_slots, test_autostart_running_at_boot)
{
	static const struct device *const modem_autostart =
		DEVICE_DT_GET(DT_NODELABEL(modem_autostart));
	static const struct gpio_dt_spec mux_gpio_autostart =
		GPIO_DT_SPEC_GET(DT_NODELABEL(sim_mux_autostart), mux_gpios);

	zassert_equal(-EBUSY, select_sim_at_boot(modem_autostart));
	zassert_equal(0, gpio_emul_output_get_dt(&mux_gpio_autostart), "SIM lines switched");

	/* Powered up on the default slot */
	expect_state(modem_autostart, TEST_BACKEND_STATE_AT);
	zassert_equal(0, gpio_emul_output_get_dt(&mux_gpio_autostart), "SIM lines switched");
}

/* The status GPIO tells an autostarting modem is off at boot: its SIM lines are switched */
ZTEST(modem_cellular_sim_slots, test_autostart_status_off_at_boot)
{
	static const struct device *const modem_autostart_status =
		DEVICE_DT_GET(DT_NODELABEL(modem_autostart_status));
	static const struct gpio_dt_spec mux_gpio_autostart_status =
		GPIO_DT_SPEC_GET(DT_NODELABEL(sim_mux_autostart_status), mux_gpios);
	static const struct gpio_dt_spec status_gpio =
		GPIO_DT_SPEC_GET(DT_NODELABEL(modem_autostart_status), mdm_status_gpios);

	zassert_ok(gpio_pin_configure_dt(&status_gpio, GPIO_INPUT));
	zassert_ok(gpio_emul_input_set_dt(&status_gpio, 0));

	zassert_ok(select_sim_at_boot(modem_autostart_status));
	zassert_equal(1, gpio_emul_output_get_dt(&mux_gpio_autostart_status),
		      "SIM lines not switched");
}

ZTEST_SUITE(modem_cellular_sim_slots, NULL, modem_test_setup, modem_test_before,
	    modem_test_after, NULL);
