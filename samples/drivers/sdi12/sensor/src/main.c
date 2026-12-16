/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sdi12/sdi12.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

#define SDI12_NODE DT_ALIAS(sdi12)

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(SDI12_NODE), "no enabled sdi12 alias in the devicetree");

/** Seconds the simulated measurement takes. */
#define MEASURE_SEC 3U

/** Values the simulated measurement produces. */
#define MEASURE_VALUES 2U

static void measurement_done(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(measurement, measurement_done);

static const struct sdi12_id sensor_id = {
	.version_major = 1U,
	.version_minor = 4U,
	.vendor = "ZEPHYR",
	.model = "SIM",
	.sensor_version = "001",
};

static int sensor_start(struct sdi12_sensor *sensor, enum sdi12_sensor_request request,
			uint8_t index, struct sdi12_measurement *meas)
{
	if (index != 0U) {
		return -ENOTSUP;
	}

	meas->n_values = MEASURE_VALUES;

	switch (request) {
	case SDI12_SENSOR_REQUEST_VERIFY:
		meas->ready_sec = 0U;
		meas->n_values = 1U;
		break;
	case SDI12_SENSOR_REQUEST_CONTINUOUS:
		meas->ready_sec = 0U;
		break;
	default:
		meas->ready_sec = MEASURE_SEC;
		k_work_reschedule(&measurement, K_SECONDS(MEASURE_SEC - 1U));
		break;
	}

	LOG_INF("measurement started, %u values in %u s", meas->n_values, meas->ready_sec);

	return 0;
}

static int sensor_collect(struct sdi12_sensor *sensor, float *values, size_t max_values)
{
	uint32_t uptime = (uint32_t)(k_uptime_get() / MSEC_PER_SEC);

	if (max_values < MEASURE_VALUES) {
		return -ENOSPC;
	}

	values[0] = 20.0f + (float)(uptime % 100U) / 10.0f;
	values[1] = -(float)(uptime % 50U) / 100.0f;

	LOG_INF("values collected");

	return MEASURE_VALUES;
}

static const struct sdi12_sensor_api sensor_api = {
	.start = sensor_start,
	.collect = sensor_collect,
};

static struct sdi12_sensor sensor = {
	.bus = SDI12_DT_GET(SDI12_NODE),
	.api = &sensor_api,
	.id = &sensor_id,
	.addr = '0',
	.decimals = 2U,
};

static void measurement_done(struct k_work *work)
{
	ARG_UNUSED(work);

	if (sdi12_sensor_notify_ready(&sensor) == 0) {
		LOG_INF("service request sent");
	}
}

int main(void)
{
	int ret = sdi12_sensor_start(&sensor);

	if (ret != 0) {
		LOG_ERR("sensor failed to start (%d)", ret);
		return 0;
	}

	LOG_INF("Sensor answering at address '%c'", sensor.addr);

	return 0;
}
