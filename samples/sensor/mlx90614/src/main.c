/*
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

int main(void)
{
	const struct device *const dev = DEVICE_DT_GET_ONE(melexis_mlx90614);
	struct sensor_value die, object;
	int ret;

	if (!device_is_ready(dev)) {
		printk("%s is not ready\n", dev->name);
		return 0;
	}

	while (true) {
		ret = sensor_sample_fetch(dev);
		if (ret < 0) {
			printk("Fetch failed: %d\n", ret);
		} else {
			sensor_channel_get(dev, SENSOR_CHAN_DIE_TEMP, &die);
			sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_TEMP, &object);

			printk("die: %.2f C, object: %.2f C\n", sensor_value_to_double(&die),
			       sensor_value_to_double(&object));
		}

		/*
		 * Constant bus traffic couples noise into the sensor, so keep
		 * the bus quiet for longer than the sensor's settling time
		 * (up to 1.33 s for narrow field of view parts).
		 */
		k_sleep(K_SECONDS(2));
	}

	return 0;
}
