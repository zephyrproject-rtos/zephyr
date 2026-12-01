/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/otp.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#if defined(CONFIG_SOC_SERIES_IMXRT7XX)
#define OTP_SHADOW_SIZE (488U * sizeof(uint32_t))
#else
#define OTP_SHADOW_SIZE (496U * sizeof(uint32_t))
#endif

int main(void)
{
	const struct device *otp_dev = DEVICE_DT_GET(DT_NODELABEL(ocotp));
	uint8_t buffer[16];
	int failures = 0;
	int ret;

	printk("OTP_TEST: START\n");

	if (!device_is_ready(otp_dev)) {
		printk("OTP_TEST: FAIL device_not_ready\n");
		return 0;
	}
	printk("OTP_TEST: PASS device_ready\n");

	ret = otp_read(otp_dev, 0, buffer, sizeof(buffer));
	if (ret != 0) {
		printk("OTP_TEST: FAIL valid_read ret=%d\n", ret);
		failures++;
	} else {
		printk("OTP_TEST: PASS valid_read\n");
	}

	ret = otp_read(otp_dev, -1, buffer, sizeof(buffer));
	if (ret != -EINVAL) {
		printk("OTP_TEST: FAIL negative_offset ret=%d\n", ret);
		failures++;
	} else {
		printk("OTP_TEST: PASS negative_offset\n");
	}

	ret = otp_read(otp_dev, 0, NULL, sizeof(buffer));
	if (ret != -EINVAL) {
		printk("OTP_TEST: FAIL null_buffer ret=%d\n", ret);
		failures++;
	} else {
		printk("OTP_TEST: PASS null_buffer\n");
	}

	ret = otp_read(otp_dev, OTP_SHADOW_SIZE, buffer, 1);
	if (ret != -EINVAL) {
		printk("OTP_TEST: FAIL out_of_range ret=%d\n", ret);
		failures++;
	} else {
		printk("OTP_TEST: PASS out_of_range\n");
	}

	printk("OTP_TEST: %s failures=%d\n", failures == 0 ? "PASS" : "FAIL", failures);
	return 0;
}
