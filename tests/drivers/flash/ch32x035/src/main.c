/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Chen Ren
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/ztest.h>

#define FLASH_CONTROLLER_NODE DT_CHOSEN(zephyr_flash_controller)

ZTEST(ch32x035_flash, test_device_ready_and_geometry)
{
	const struct device *dev = DEVICE_DT_GET(FLASH_CONTROLLER_NODE);
	const struct flash_parameters *params;
	uint64_t size;

	zassert_true(device_is_ready(dev));
	params = flash_get_parameters(dev);
	zassert_not_null(params);
	zassert_equal(params->write_block_size, 256);
	zassert_ok(flash_get_size(dev, &size));
	zassert_equal(size, 62 * 1024);
}

ZTEST_SUITE(ch32x035_flash, NULL, NULL, NULL, NULL, NULL);
