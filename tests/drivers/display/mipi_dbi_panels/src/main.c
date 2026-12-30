/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Run the display API conformance checks on every MIPI DBI panel driver, on
 * emulated buses. This verifies how the drivers implement the display API,
 * not that they drive a real panel correctly.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/fff.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "display_api_check.h"
#include "spi_sink_emul.h"

/* For the zephyr,fake-pwm driver used by the hx8353e PWM panel */
DEFINE_FFF_GLOBALS;

/* See mipi_dbi_panels.dtsi */
#define PANELS_GPIO      DT_NODELABEL(gpio0)
#define PANELS_READY_PIN 29

struct panel {
	const struct device *dev;
	const struct emul *sink_emul;
};

#define PANEL(node_id) {.dev = DEVICE_DT_GET(node_id), .sink_emul = SPI_SINK_EMUL_GET(node_id)},
#define HOST_PANELS(node_id) DT_FOREACH_CHILD_STATUS_OKAY(node_id, PANEL)

static const struct panel panels[] = {
	DT_FOREACH_STATUS_OKAY(zephyr_mipi_dbi_spi, HOST_PANELS)
	DT_FOREACH_STATUS_OKAY(zephyr_mipi_dbi_bitbang, HOST_PANELS)
};

/* Let the panel drivers polling a "ready when active" input proceed */
static int panels_ready_input_set(void)
{
	const struct device *gpio = DEVICE_DT_GET(PANELS_GPIO);
	int ret;

	ret = gpio_pin_configure(gpio, PANELS_READY_PIN, GPIO_INPUT);
	if (ret < 0) {
		return ret;
	}

	return gpio_emul_input_set(gpio, PANELS_READY_PIN, 1);
}

/* After the GPIO controllers, before the displays */
BUILD_ASSERT(CONFIG_GPIO_INIT_PRIORITY < 60 && CONFIG_DISPLAY_INIT_PRIORITY > 60);
SYS_INIT(panels_ready_input_set, POST_KERNEL, 60);

ZTEST(mipi_dbi_panels, test_ready)
{
	int not_ready = 0;

	for (size_t i = 0; i < ARRAY_SIZE(panels); i++) {
		if (!device_is_ready(panels[i].dev)) {
			printk("%s: not ready\n", panels[i].dev->name);
			not_ready++;
		}
	}

	zassert_equal(not_ready, 0, "%d of %zu panels not ready", not_ready, ARRAY_SIZE(panels));
}

ZTEST(mipi_dbi_panels, test_display_api)
{
	int errors = 0;

	for (size_t i = 0; i < ARRAY_SIZE(panels); i++) {
		if (!device_is_ready(panels[i].dev)) {
			continue;
		}

		errors += display_api_check_all(panels[i].dev);
	}

	zassert_equal(errors, 0, "%d display API violations, see above", errors);
}

ZTEST(mipi_dbi_panels, test_bus_traffic_and_errors)
{
	int errors = 0;

	for (size_t i = 0; i < ARRAY_SIZE(panels); i++) {
		const struct device *dev = panels[i].dev;
		struct spi_sink *sink = spi_sink_get(panels[i].sink_emul);
		struct display_capabilities caps;
		uint32_t transfers;
		size_t size;
		void *buf;
		int rc;

		if ((sink == NULL) || !device_is_ready(dev)) {
			continue;
		}

		/* Drivers may defer bus transfers while the display is blanked */
		(void)display_blanking_off(dev);

		display_get_capabilities(dev, &caps);
		size = display_api_check_frame_size(&caps);
		buf = k_calloc(size, 1);
		zassert_not_null(buf);

		/* A write reaches the bus */
		transfers = sink->transfers;
		rc = display_api_check_write_frame(dev, buf, size);
		if ((rc == 0) && (sink->transfers == transfers)) {
			errors += display_api_check_report(dev, "write", "no bus transfer", rc);
		}

		/* A bus error is reported, not swallowed */
		sink->fail = true;
		rc = display_api_check_write_frame(dev, buf, size);
		sink->fail = false;
		if (rc == 0) {
			errors += display_api_check_report(dev, "write", "bus error not reported",
							   rc);
		}

		/* The driver recovers once the bus works again */
		rc = display_api_check_write_frame(dev, buf, size);
		if (rc != 0) {
			errors += display_api_check_report(dev, "write",
							   "no recovery after bus error", rc);
		}

		k_free(buf);
	}

	zassert_equal(errors, 0, "%d bus related violations, see above", errors);
}

ZTEST_SUITE(mipi_dbi_panels, NULL, NULL, NULL, NULL, NULL);
