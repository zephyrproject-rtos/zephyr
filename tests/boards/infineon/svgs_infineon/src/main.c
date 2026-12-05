/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/misc/svgs_infineon/svgs_infineon.h>

#define SVGS_NODE DT_NODELABEL(svgs0)

static const struct device *const svgs_dev = DEVICE_DT_GET(SVGS_NODE);

static struct k_sem cb_sem;
static uint32_t cb_events;

static void svgs_test_callback(const struct device *dev, uint32_t glitch_events, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	cb_events = glitch_events;
	k_sem_give(&cb_sem);
}

ZTEST(svgs_infineon, test_device_ready)
{
	zassert_not_null(svgs_dev, "SVGS device pointer is NULL");
	zassert_true(device_is_ready(svgs_dev), "SVGS device is not ready");
}

ZTEST(svgs_infineon, test_callback_on_injected_glitch)
{
	static const struct {
		uint32_t flag;
		const char *name;
	} glitch_cases[] = {
		{SVGS_INFINEON_GLITCH_UVC, "UVC"},
		{SVGS_INFINEON_GLITCH_OVC, "OVC"},
		{SVGS_INFINEON_GLITCH_UVFC, "UVFC"},
		{SVGS_INFINEON_GLITCH_NVC, "NVC"},
		{SVGS_INFINEON_GLITCH_HVC, "HVC"},
		{SVGS_INFINEON_GLITCH_ALL, "ALL"},
	};

	svgs_infineon_set_callback(svgs_dev, svgs_test_callback, NULL);

	ARRAY_FOR_EACH(glitch_cases, i) {
		k_sem_reset(&cb_sem);
		cb_events = 0U;

		svgs_infineon_inject_glitch(svgs_dev, glitch_cases[i].flag);

		zassert_ok(k_sem_take(&cb_sem, K_MSEC(100)),
			   "Callback was not invoked for %s glitch (0x%08x)",
			   glitch_cases[i].name, glitch_cases[i].flag);
		zassert_equal(cb_events, glitch_cases[i].flag,
			      "Expected %s glitch (0x%08x), got 0x%08x",
			      glitch_cases[i].name, glitch_cases[i].flag, cb_events);
		TC_PRINT("Received SVGS %s glitch (0x%02x)\n",
			 glitch_cases[i].name, cb_events);
	}

	svgs_infineon_set_callback(svgs_dev, NULL, NULL);
}

ZTEST(svgs_infineon, test_callback_unregister)
{
	k_sem_reset(&cb_sem);
	cb_events = 0U;

	svgs_infineon_set_callback(svgs_dev, svgs_test_callback, NULL);
	svgs_infineon_set_callback(svgs_dev, NULL, NULL);
	svgs_infineon_inject_glitch(svgs_dev, SVGS_INFINEON_GLITCH_OVC);

	zassert_equal(k_sem_take(&cb_sem, K_MSEC(100)), -EAGAIN,
		      "Callback was invoked despite unregistration");
	zassert_equal(cb_events, 0U, "Callback events mutated despite unregistration");

	svgs_infineon_set_callback(svgs_dev, svgs_test_callback, NULL);
	svgs_infineon_inject_glitch(svgs_dev, SVGS_INFINEON_GLITCH_OVC);

	zassert_ok(k_sem_take(&cb_sem, K_MSEC(100)),
		   "Callback was not invoked after re-registration");
	zassert_true((cb_events & SVGS_INFINEON_GLITCH_OVC) != 0U,
		     "Expected OVC glitch flag, got 0x%08x", cb_events);

	svgs_infineon_set_callback(svgs_dev, NULL, NULL);
}

static void *svgs_setup(void)
{
	k_sem_init(&cb_sem, 0, 1);
	return NULL;
}

ZTEST_SUITE(svgs_infineon, NULL, svgs_setup, NULL, NULL, NULL);
