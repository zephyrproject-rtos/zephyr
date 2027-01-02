/*
 * Copyright (c) 2026 Mohammad Rouful Azim
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

static const struct device *ina226 = DEVICE_DT_GET_ANY(ti_ina226);

int main(void)
{
	struct sensor_value v_bus;
	struct sensor_value power;
	struct sensor_value current;
	int64_t energy_uwh = 0;
	int64_t last_ms = k_uptime_get();

	if (!device_is_ready(ina226)) {
		printk("INA226 device not ready\n");
		return 0;
	}

	while (1) {
		int64_t now_ms;
		int64_t elapsed_ms;
		int32_t power_mw;

		sensor_sample_fetch(ina226);
		sensor_channel_get(ina226, SENSOR_CHAN_VOLTAGE, &v_bus);
		sensor_channel_get(ina226, SENSOR_CHAN_POWER, &power);
		sensor_channel_get(ina226, SENSOR_CHAN_CURRENT, &current);

		/* Integrate power over time to accumulate energy. */
		now_ms = k_uptime_get();
		elapsed_ms = now_ms - last_ms;
		last_ms = now_ms;
		power_mw = power.val1 * 1000 + power.val2 / 1000;
		energy_uwh += (int64_t)power_mw * elapsed_ms / 3600;

		printk("Bus: %d.%06d [V] -- Power: %d.%06d [W] -- "
		       "Current: %d.%06d [A] -- Energy: %lld.%03lld [mWh]\n",
		       v_bus.val1, v_bus.val2, power.val1, power.val2,
		       current.val1, current.val2, energy_uwh / 1000,
		       energy_uwh % 1000);

		k_sleep(K_SECONDS(2));
	}

	return 0;
}
