/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file Sample app to demonstrate servomotor control
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/device.h>
#include <zephyr/drivers/servo.h>

static const struct device *const servo = DEVICE_DT_GET(DT_NODELABEL(servo));
static const int32_t min_position = DT_PROP_BY_IDX(DT_NODELABEL(servo), position_range, 0);
static const int32_t max_position = DT_PROP_BY_IDX(DT_NODELABEL(servo), position_range, 1);

#define STEP (10 * 1000)

enum direction {
	DOWN,
	UP,
};

int main(void)
{
	int32_t position = min_position;
	enum direction dir = UP;
	int ret;

	printk("Servomotor control\n");

	if (!device_is_ready(servo)) {
		printk("Error: servo device %s is not ready\n", servo->name);
		return 0;
	}

	ret = servo_enable(servo);
	if (ret < 0) {
		printk("Error %d: failed to enable servo\n", ret);
		return 0;
	}

	while (1) {
		ret = servo_set_position(servo, position);
		if (ret < 0) {
			printk("Error %d: failed to set position\n", ret);
			return 0;
		}

		if (dir == DOWN) {
			position -= STEP;

			if (position <= min_position) {
				dir = UP;
				position = min_position;
			}
		} else {
			position += STEP;

			if (position >= max_position) {
				dir = DOWN;
				position = max_position;
			}
		}

		k_sleep(K_SECONDS(1));
	}
	return 0;
}
