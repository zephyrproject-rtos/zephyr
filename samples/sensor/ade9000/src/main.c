/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ADE9000 sample: prints the rms values, powers, line frequency, angles,
 *        THD, energies and the die temperature once per interval.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/ade9000.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <stdio.h>

#include "waveform.h"

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

/** Three phase channel of the output table */
struct app_channel {
	/** Name in the output */
	const char *name;
	/** Unit in the output */
	const char *unit;
	/** Custom channel of the ADE9000 */
	enum sensor_channel_ade9000 chan;
};

/** Channels printed with every output, one value per phase */
static const struct app_channel app_channels[] = {
	{"VRMS", "V", SENSOR_CHAN_ADE9000_VRMS},
	{"IRMS", "A", SENSOR_CHAN_ADE9000_IRMS},
	{"VFRMS", "V", SENSOR_CHAN_ADE9000_VFRMS},
	{"IFRMS", "A", SENSOR_CHAN_ADE9000_IFRMS},
	{"P", "W", SENSOR_CHAN_ADE9000_WATT},
	{"Q", "var", SENSOR_CHAN_ADE9000_VAR},
	{"S", "VA", SENSOR_CHAN_ADE9000_VA},
	{"PF", "", SENSOR_CHAN_ADE9000_PF},
	{"FREQ", "Hz", SENSOR_CHAN_ADE9000_FREQ},
	{"ANGL_VV", "deg", SENSOR_CHAN_ADE9000_ANGL_VV},
	{"ANGL_VI", "deg", SENSOR_CHAN_ADE9000_ANGL_VI},
	{"VTHD", "%", SENSOR_CHAN_ADE9000_VTHD},
	{"ITHD", "%", SENSOR_CHAN_ADE9000_ITHD},
	{"WATTHR", "Wh", SENSOR_CHAN_ADE9000_WATTHR},
	{"VARHR", "varh", SENSOR_CHAN_ADE9000_VARHR},
	{"VAHR", "VAh", SENSOR_CHAN_ADE9000_VAHR},
};

static const struct device *const app_dev = DEVICE_DT_GET_ONE(adi_ade9000);

/**
 * @brief     Print the last fetched values of one three phase channel.
 * @param ch  Channel
 */
static void app_print_channel(const struct app_channel *ch)
{
	struct sensor_value val[ADE9000_PHASE_COUNT];
	int ret;

	ret = sensor_channel_get(app_dev, (enum sensor_channel)ch->chan, val);
	if (ret) {
		LOG_ERR("Channel %s: %d", ch->name, ret);

		return;
	}

	printf("%-8s %12.3f %12.3f %12.3f  %s\n", ch->name, sensor_value_to_double(&val[0]),
	       sensor_value_to_double(&val[1]), sensor_value_to_double(&val[2]), ch->unit);
}

/**
 * @brief   Fetch all channels and print them.
 * @return  0 on success, negative errno of the sensor API otherwise
 */
static int app_print_measurement(void)
{
	struct sensor_value val;
	int ret;

	/* Reads all rms, power, angle and THD registers, the energy counters and the temperature */
	ret = sensor_sample_fetch(app_dev);
	if (ret) {
		return ret;
	}

	printf("\n%-8s %12s %12s %12s\n", "", "Phase A", "Phase B", "Phase C");
	for (size_t i = 0; i < ARRAY_SIZE(app_channels); i++) {
		app_print_channel(&app_channels[i]);
	}

	ret = sensor_channel_get(app_dev, (enum sensor_channel)SENSOR_CHAN_ADE9000_NIRMS, &val);
	if (ret) {
		return ret;
	}

	printf("%-8s %12.3f  A\n", "NIRMS", sensor_value_to_double(&val));

	ret = sensor_channel_get(app_dev, SENSOR_CHAN_DIE_TEMP, &val);
	if (ret) {
		return ret;
	}

	printf("%-8s %12.1f  degC\n", "TEMP", sensor_value_to_double(&val));

	return 0;
}

int main(void)
{
	int ret;

	if (!device_is_ready(app_dev)) {
		LOG_ERR("%s not ready", app_dev->name);

		return 0;
	}

	if (IS_ENABLED(CONFIG_SAMPLE_WAVEFORM)) {
		ret = waveform_start(app_dev);
		if (ret) {
			LOG_ERR("Waveform buffer: %d", ret);
		}
	}

	while (true) {
		ret = app_print_measurement();
		if (ret) {
			LOG_ERR("Measurement: %d", ret);
		}

		k_msleep(CONFIG_SAMPLE_PRINT_INTERVAL_MS);
	}

	return 0;
}
