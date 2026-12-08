/*
 * Copyright (c) 2019-2024 Vestas Wind Systems A/S
 * Copyright (c) 2026 Testo SE & Co. KGaA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(main, CONFIG_LOG_DEFAULT_LEVEL);

int main(void)
{
	const struct device *const rtd = DEVICE_DT_GET(DT_NODELABEL(rtd));
	struct sensor_value resistance;
	struct sensor_value temperature;
	int err;

	if (!device_is_ready(rtd)) {
		LOG_ERR("RTD sensor not ready");
		return 0;
	}

	while (true) {
		err = sensor_sample_fetch(rtd);
		if (err == 0) {
			err = sensor_channel_get(rtd, SENSOR_CHAN_RESISTANCE, &resistance);
		}
		if (err == 0) {
			err = sensor_channel_get(rtd, SENSOR_CHAN_AMBIENT_TEMP, &temperature);
		}

		if (err != 0) {
			LOG_ERR("failed to read RTD (err %d)", err);
		} else {
			printf("R: %.02f ohm\n", sensor_value_to_double(&resistance));
			printf("T: %.02f degC\n", sensor_value_to_double(&temperature));
		}

		k_sleep(K_MSEC(1000));
	}

	return 0;
}
