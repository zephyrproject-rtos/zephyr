/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/ads7142.h>

#define ADS7142_NODE DT_NODELABEL(ads7142)

static const struct device *const dev = DEVICE_DT_GET(ADS7142_NODE);

static int read_and_print(void)
{
	struct sensor_value ch0;
	struct sensor_value ch1;
	int rc;

	rc = sensor_sample_fetch(dev);
	if (rc < 0) {
		return rc;
	}

	rc = sensor_channel_get(dev, SENSOR_CHAN_ADS7142_VOLTAGE_CH0, &ch0);
	if (rc < 0) {
		return rc;
	}

	if (!DT_PROP(ADS7142_NODE, dual_channel)) {
		printk("CH0 %d.%06d V\n", ch0.val1, ch0.val2);
		return 0;
	}

	rc = sensor_channel_get(dev, SENSOR_CHAN_ADS7142_VOLTAGE_CH1, &ch1);
	if (rc < 0) {
		return rc;
	}

	printk("CH0 %d.%06d V  CH1 %d.%06d V\n", ch0.val1, ch0.val2, ch1.val1, ch1.val2);
	return 0;
}

int main(void)
{
	int rc;

	if (!device_is_ready(dev)) {
		printk("ads7142 not ready\n");
		return 0;
	}

	while (1) {
		rc = read_and_print();
		if (rc < 0) {
			printk("read failed: %d\n", rc);
		}

		k_sleep(K_SECONDS(1));
	}

	return 0;
}
