/*
 * Copyright (c) 2026 A Blue Thing In The Cloud S.L.U.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uwb/dw3110.h>

int main(void)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(dw3110));
	struct dw3110_info info;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	return dw3110_get_info(dev, &info);
}
