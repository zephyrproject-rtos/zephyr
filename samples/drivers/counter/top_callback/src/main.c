/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

static void top_callback(const struct device *dev, void *user_data)
{
	uint32_t *callback_count = user_data;

	ARG_UNUSED(dev);

	(*callback_count)++;
	printk("Top callback: %u\n", *callback_count);
}

int main(void)
{
	const struct device *const counter = DEVICE_DT_GET(DT_ALIAS(counter));
	static uint32_t callback_count;
	struct counter_top_cfg top_cfg = {
		.callback = top_callback,
		.user_data = &callback_count,
	};
	int err;

	printk("Counter top callback sample\n");

	if (!device_is_ready(counter)) {
		printk("Counter device is not ready\n");
		return -ENODEV;
	}

	top_cfg.ticks = counter_us_to_ticks(counter, USEC_PER_SEC);
	if (top_cfg.ticks == 0U || top_cfg.ticks > counter_get_max_top_value(counter)) {
		printk("Counter cannot represent a one-second top value\n");
		return -EINVAL;
	}

	err = counter_set_top_value(counter, &top_cfg);
	if (err != 0) {
		printk("Failed to set top value (err %d)\n", err);
		return err;
	}

	printk("Top set to %u ticks (1 second)\n", top_cfg.ticks);

	err = counter_start(counter);
	if (err != 0) {
		printk("Failed to start counter (err %d)\n", err);
		return err;
	}

	return 0;
}
