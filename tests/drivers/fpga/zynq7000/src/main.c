/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/fpga.h>
#include <zephyr/ztest.h>

ZTEST(zynq_devcfg, test_reject_invalid_image)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(devcfg));
	static uint32_t __aligned(8) no_sync[4];
	/* Valid sync word, so only the alignment check can reject &sync[1] */
	static uint32_t __aligned(8) sync[2] = {0, 0xaa995566U};
	enum FPGA_status before;

	zassert_true(device_is_ready(dev));
	before = fpga_get_status(dev);
	zassert_equal(fpga_load(dev, no_sync, sizeof(no_sync)), -EINVAL);
	zassert_equal(fpga_load(dev, &sync[1], sizeof(uint32_t)), -EINVAL);
	zassert_equal(fpga_get_status(dev), before);
}

ZTEST_SUITE(zynq_devcfg, NULL, NULL, NULL, NULL, NULL);
