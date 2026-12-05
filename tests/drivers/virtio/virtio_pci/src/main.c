/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/ztest.h>

ZTEST_SUITE(virtio_pci, NULL, NULL, NULL, NULL, NULL);

ZTEST(virtio_pci, test_missing_device_fails_probe)
{
	const struct device *const dev = DEVICE_DT_GET(DT_NODELABEL(virtio_input_pci));

	zassert_false(device_is_ready(dev));
}
