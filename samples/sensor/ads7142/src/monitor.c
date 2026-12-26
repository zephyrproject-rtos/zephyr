/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * ADS7142 demo 2: window monitoring in autonomous mode.
 *
 * Monitors CH0 and, with the dual-channel devicetree property, CH1. Each
 * channel has its own window of START_UV +/- STEP_UV. When a voltage leaves
 * its window, the voltage that tripped the alert and the crossed threshold
 * are logged, and the window of that channel is moved by STEP_UV in that
 * direction. Large jumps are therefore followed in steps, one alert per step.
 *
 * After an alert the driver masks the tripped channel until monitoring is
 * restarted, so a channel outside its window does not hide alerts of the
 * other channel. sensor_trigger_set() with a handler re-arms all channels.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/ads7142.h>

#define ADS7142_NODE DT_NODELABEL(ads7142)
#define NUM_CH       (DT_PROP(ADS7142_NODE, dual_channel) ? 2 : 1)

#define AVDD_UV  DT_PROP(ADS7142_NODE, avdd_microvolt)
#define START_UV 1500000
#define STEP_UV  100000

/* Keep both thresholds inside the 12-bit code range (0 .. AVDD - 1 LSB). */
#define MIN_CENTER_UV STEP_UV
#define MAX_CENTER_UV (AVDD_UV - (AVDD_UV / 4096) - STEP_UV)

static const struct device *const dev = DEVICE_DT_GET(ADS7142_NODE);

static const enum sensor_channel chans[] = {
	(enum sensor_channel)SENSOR_CHAN_ADS7142_VOLTAGE_CH0,
	(enum sensor_channel)SENSOR_CHAN_ADS7142_VOLTAGE_CH1,
};

/* One threshold trigger covers all channels. */
static const struct sensor_trigger trig = {
	.type = SENSOR_TRIG_THRESHOLD,
	.chan = SENSOR_CHAN_ALL,
};

/* Count limit 1: main() checks all channels after an alert, one pending alert is enough. */
static K_SEM_DEFINE(alert_sem, 0, 1);

/*
 * Runs in the driver worker with the driver lock held (recursive): channel_get/attr_get and
 * trigger_set(NULL) are allowed.
 */
static void alert_handler(const struct device *d, const struct sensor_trigger *t)
{
	ARG_UNUSED(d);
	ARG_UNUSED(t);

	k_sem_give(&alert_sem);
}

/* Call only while monitoring is disabled, otherwise each attr_set restarts the sequence. */
static int set_window(uint8_t ch, int32_t center_uv)
{
	struct sensor_value lower;
	struct sensor_value upper;
	int rc;

	sensor_value_from_micro(&lower, center_uv - STEP_UV);
	sensor_value_from_micro(&upper, center_uv + STEP_UV);

	rc = sensor_attr_set(dev, chans[ch], SENSOR_ATTR_LOWER_THRESH, &lower);
	if (rc == 0) {
		rc = sensor_attr_set(dev, chans[ch], SENSOR_ATTR_UPPER_THRESH, &upper);
	}
	if (rc < 0) {
		printk("CH%u set window failed: %d\n", ch, rc);
		return rc;
	}

	printk("CH%u window %d.%06d .. %d.%06d V\n", ch, lower.val1, lower.val2, upper.val1,
	       upper.val2);
	return 0;
}

/* Logs the alert of one channel and returns the direction: 1 upper, -1 lower, 0 none. */
static int report_alert(uint8_t ch)
{
	struct sensor_value volt;
	struct sensor_value src;
	struct sensor_value thresh;
	enum sensor_attribute attr;
	int rc;

	rc = sensor_attr_get(dev, chans[ch],
			     (enum sensor_attribute)SENSOR_ATTR_ADS7142_ALERT_SOURCE, &src);
	if (rc < 0) {
		printk("CH%u alert source read failed: %d\n", ch, rc);
		return 0;
	}
	if (src.val1 == 0) {
		return 0;
	}

	attr = (src.val1 > 0) ? SENSOR_ATTR_UPPER_THRESH : SENSOR_ATTR_LOWER_THRESH;
	rc = sensor_channel_get(dev, chans[ch], &volt);
	if (rc == 0) {
		rc = sensor_attr_get(dev, chans[ch], attr, &thresh);
	}
	if (rc < 0) {
		printk("CH%u alert data read failed: %d\n", ch, rc);
		return src.val1;
	}

	printk("CH%u ALERT %s: %d.%06d V crossed threshold %d.%06d V\n", ch,
	       (src.val1 > 0) ? "upper" : "lower", volt.val1, volt.val2, thresh.val1, thresh.val2);

	return src.val1;
}

/* Sets the start window of each channel and starts monitoring. */
static int start_monitoring(int32_t center_uv[])
{
	int rc = 0;

	for (uint8_t ch = 0; ch < NUM_CH && rc == 0; ch++) {
		center_uv[ch] = START_UV;
		rc = set_window(ch, center_uv[ch]);
	}
	if (rc == 0) {
		rc = sensor_trigger_set(dev, &trig, alert_handler);
	}
	return rc;
}

/* Moves the window of each tripped channel one step in the direction of its alert. */
static int move_windows(int32_t center_uv[])
{
	bool tripped = false;
	int rc = 0;

	for (uint8_t ch = 0; ch < NUM_CH && rc == 0; ch++) {
		/* Read before the window changes: thresholds read back the old window. */
		int dir = report_alert(ch);

		if (dir != 0) {
			tripped = true;
			center_uv[ch] =
				CLAMP(center_uv[ch] + dir * STEP_UV, MIN_CENTER_UV, MAX_CENTER_UV);
			rc = set_window(ch, center_uv[ch]);
		}
	}
	if (!tripped && rc == 0) {
		printk("alert without source flag\n");
	}
	return rc;
}

/* Stops monitoring, moves the windows of the tripped channels and restarts. */
static int handle_alert(int32_t center_uv[])
{
	/* Stop first, so no alert of the other channel slips in while the windows
	 * are moved. ALERT_SOURCE and the alert voltages stay readable after the stop.
	 */
	int rc = sensor_trigger_set(dev, &trig, NULL);

	if (rc < 0) {
		printk("stop monitoring failed: %d\n", rc);
	}
	/* Drop an alert that was raised before the stop, it is handled below. */
	k_sem_reset(&alert_sem);

	rc = move_windows(center_uv);

	/* Restart: re-arms all channels and resets ALERT_SOURCE. */
	if (rc == 0) {
		rc = sensor_trigger_set(dev, &trig, alert_handler);
	}
	return rc;
}

int main(void)
{
	int32_t center_uv[NUM_CH];

	if (!device_is_ready(dev)) {
		printk("ads7142 not ready\n");
		return 0;
	}

	if (start_monitoring(center_uv) < 0) {
		printk("start monitoring failed\n");
		return 0;
	}

	while (1) {
		k_sem_take(&alert_sem, K_FOREVER);

		if (handle_alert(center_uv) < 0) {
			printk("restart monitoring failed\n");
			return 0;
		}
	}

	return 0;
}
