/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/kernel.h>

static int sample_uhc_event_cb(const struct device *dev, const struct uhc_event *const event)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(event);

	return 0;
}

static const struct device *sample_uhc_dev(void)
{
	return DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));
}

int main(void)
{
	const struct device *uhc = sample_uhc_dev();
	struct usb_device udev;
	uint8_t addr;
	int err;

	printk("UHC lifecycle sample\n");

	if (!device_is_ready(uhc)) {
		printk("Virtual UHC not ready\n");
		return 1;
	}

	if (!uhc_is_initialized(uhc)) {
		err = uhc_init(uhc, sample_uhc_event_cb, NULL);
		if (err != 0) {
			printk("uhc_init failed: %d\n", err);
			return 1;
		}
	}

	if (!uhc_is_enabled(uhc)) {
		err = uhc_enable(uhc);
		if (err != 0) {
			printk("uhc_enable failed: %d\n", err);
			return 1;
		}
	}

	memset(&udev, 0, sizeof(udev));

	err = uhc_device_alloc(uhc, &udev);
	if (err != 0) {
		printk("uhc_device_alloc failed: %d\n", err);
		return 1;
	}

	err = uhc_endpoints_commit(uhc, &udev);
	if (err != 0) {
		printk("uhc_endpoints_commit failed: %d\n", err);
		return 1;
	}

	err = uhc_endpoint_recover(uhc, &udev, 0x81, UHC_EP_RECOVERY_CLEAR_HALT);
	if (err != 0) {
		printk("uhc_endpoint_recover failed: %d\n", err);
		return 1;
	}

	if (uhc_device_address(uhc, &udev, &addr) != -ENOTSUP) {
		printk("uhc_device_address should return -ENOTSUP\n");
		return 1;
	}

	err = uhc_device_free(uhc, &udev);
	if (err != 0) {
		printk("uhc_device_free failed: %d\n", err);
		return 1;
	}

	printk("UHC lifecycle OK\n");

	return 0;
}
