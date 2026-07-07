/*
 * Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/ad463x.h>
#include <zephyr/kernel.h>

#define ADC_NODE     DT_NODELABEL(ad463x)
#define BLOCK_FRAMES 64

static const struct adc_dt_spec channels[] = {
	ADC_DT_SPEC_STRUCT(ADC_NODE, 0),
	ADC_DT_SPEC_STRUCT(ADC_NODE, 1),
};

static uint32_t block[BLOCK_FRAMES * 2] __aligned(64);

static int print_adc_read(void)
{
	int32_t buf[ARRAY_SIZE(channels)];
	struct adc_sequence seq = {
		.buffer = buf,
		.buffer_size = sizeof(buf),
	};
	int ret;

	ret = adc_sequence_init_dt(&channels[0], &seq);
	if (ret) {
		return ret;
	}
	seq.channels = BIT(0) | BIT(1);

	ret = adc_read_dt(&channels[0], &seq);
	if (ret) {
		printf("adc_read failed: %d\n", ret);
		return ret;
	}

	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		int32_t mv = buf[i];

		adc_raw_to_millivolts_dt(&channels[i], &mv);
		printf("channel %u: %d (%d mV)\n", (unsigned int)i, buf[i], mv);
	}
	return 0;
}

static int print_block(const struct device *dev)
{
	ssize_t got = ad463x_read_buffer(dev, block, sizeof(block));

	if (got < 0) {
		printf("ad463x_read_buffer failed: %d\n", (int)got);
		return (int)got;
	}

	printf("block of %d frames:\n", (int)(got / AD463X_FRAME_BYTES));
	for (int i = 0; i < got / AD463X_FRAME_BYTES; i++) {
		printf("%d %d\n", ad463x_raw_to_code(dev, block[2 * i]),
		       ad463x_raw_to_code(dev, block[2 * i + 1]));
	}
	return 0;
}

int main(void)
{
	const struct device *dev = DEVICE_DT_GET(ADC_NODE);

	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		if (!adc_is_ready_dt(&channels[i]) || adc_channel_setup_dt(&channels[i]) != 0) {
			printf("channel %u setup failed\n", (unsigned int)i);
			return 0;
		}
	}

	if (print_block(dev) != 0) {
		return 0;
	}

	while (print_adc_read() == 0) {
		k_msleep(1000);
	}
	return 0;
}
