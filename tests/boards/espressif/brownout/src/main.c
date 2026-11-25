/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/ztest.h>

/*
 * DEVICE_DT_GET() does not compile for a disabled node, so the ready check
 * and the disabled-node check are separate cases.
 */
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(brownout))

ZTEST(brownout, test_device_is_ready)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(brownout));

	zassert_true(device_is_ready(dev), "brown-out detector is not ready");
}

#else

ZTEST(brownout, test_node_is_disabled)
{
	zassert_false(DT_HAS_COMPAT_STATUS_OKAY(espressif_esp32_brownout),
		      "brown-out detector node is enabled");
}

#endif

ZTEST_SUITE(brownout, NULL, NULL, NULL, NULL, NULL);
