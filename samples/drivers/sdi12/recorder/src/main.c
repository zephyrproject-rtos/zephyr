/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sdi12/sdi12.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

#define SDI12_NODE DT_ALIAS(sdi12)

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(SDI12_NODE), "no enabled sdi12 alias in the devicetree");

static void report(struct sdi12_bus *bus, char addr)
{
	float values[SDI12_VALUES_MAX];
	struct sdi12_id id;
	int ret;

	ret = sdi12_read_id(bus, addr, &id);
	if (ret != 0) {
		LOG_ERR("sensor '%c': identification failed (%d)", addr, ret);
		return;
	}

	LOG_INF("sensor '%c': SDI-12 v%u.%u, vendor %s, model %s, version %s", addr,
		id.version_major, id.version_minor, id.vendor, id.model, id.sensor_version);

	ret = sdi12_measure(bus, addr, 0U, true, values, ARRAY_SIZE(values));
	if (ret < 0) {
		LOG_ERR("sensor '%c': measurement failed (%d)", addr, ret);
		return;
	}

	for (int i = 0; i < ret; i++) {
		LOG_INF("sensor '%c': value %d: %f", addr, i, (double)values[i]);
	}
}

int main(void)
{
	struct sdi12_bus *bus = SDI12_DT_GET(SDI12_NODE);
	char addrs[SDI12_ADDR_COUNT];
	int found;

	found = sdi12_scan(bus, addrs, ARRAY_SIZE(addrs));
	if (found < 0) {
		LOG_ERR("scan failed (%d)", found);
		return 0;
	}

	LOG_INF("Number of sensors found on bus: %d", found);

	for (int i = 0; i < found; i++) {
		report(bus, addrs[i]);
	}

	return 0;
}
