/*
 * Copyright (c) 2026 STMicroelectronics
 * SPDX-FileCopyrightText: 2026 Abderrahmane JARMOUNI
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include <zephyr/drivers/display.h>

#define KNOWN_EVENTS                                                                               \
	(DISPLAY_EVENT_LINE_INT | DISPLAY_EVENT_VSYNC | DISPLAY_EVENT_FRAME_DONE |                 \
	 DISPLAY_EVENT_FIFO_UNDERFLOW)

static const struct device *dev = DEVICE_DT_GET(DT_ALIAS(test_display_ctrl));
static struct display_capabilities disp_capabilities;
static uint32_t cb_handle;
static uint32_t cb_handle_2;

static enum display_event_result display_cb_handler(const struct device *dev, uint32_t evt,
						    const struct display_event_data *data,
						    void *user_data)
{
	return DISPLAY_EVENT_RESULT_CONTINUE;
}

/*
 * A driver is allowed to support only one invocation context, and reports
 * the other one with -ENOTSUP: try ISR context first, then thread context.
 */
static int register_cb(uint32_t event_mask, uint32_t *handle)
{
	int res;

	res = display_register_event_cb(dev, display_cb_handler, NULL, event_mask, true, handle);
	if (res == -ENOTSUP) {
		res = display_register_event_cb(dev, display_cb_handler, NULL, event_mask, false,
						handle);
	}

	return res;
}

static void unregister_cb(uint32_t *handle)
{
	if (*handle != 0U) {
		(void)display_unregister_event_cb(dev, *handle);
		*handle = 0U;
	}
}

static void skip_if_no_events(void)
{
	if (disp_capabilities.supported_events == 0U) {
		ztest_test_skip();
	}
}

static void display_callbacks_before(void *fixture)
{
	ARG_UNUSED(fixture);

	if (!device_is_ready(dev)) {
		ztest_test_skip();
	}

	display_get_capabilities(dev, &disp_capabilities);
}

static void display_callbacks_after(void *fixture)
{
	ARG_UNUSED(fixture);

	unregister_cb(&cb_handle);
	unregister_cb(&cb_handle_2);
}

ZTEST(display_callbacks, test_supported_events_registration)
{
	uint32_t events = disp_capabilities.supported_events;
	int res;

	skip_if_no_events();

	while (events != 0U) {
		uint32_t event = events & -events;

		events &= ~event;

		res = register_cb(event, &cb_handle);
		zassert_ok(res, "Failed to register callback for event 0x%x: %d", event, res);
		zassert_not_equal(cb_handle, 0U, "Zero handle for event 0x%x", event);

		res = display_unregister_event_cb(dev, cb_handle);
		zassert_ok(res, "Failed to unregister callback for event 0x%x: %d", event, res);
		cb_handle = 0U;
	}
}

ZTEST(display_callbacks, test_all_supported_events_registration)
{
	int res;

	skip_if_no_events();

	res = register_cb(disp_capabilities.supported_events, &cb_handle);
	zassert_ok(res, "Failed to register callback for events 0x%x: %d",
		   disp_capabilities.supported_events, res);
	zassert_not_equal(cb_handle, 0U, "Zero handle for events 0x%x",
			  disp_capabilities.supported_events);

	res = display_unregister_event_cb(dev, cb_handle);
	zassert_ok(res, "Failed to unregister callback: %d", res);
	cb_handle = 0U;
}

ZTEST(display_callbacks, test_empty_event_mask)
{
	int res;

	skip_if_no_events();

	res = register_cb(0U, &cb_handle);
	zassert_equal(res, -EINVAL, "Empty event mask should be rejected with -EINVAL: %d", res);
}

ZTEST(display_callbacks, test_unknown_event)
{
	/* Use an event bit that's unlikely to ever be defined */
	uint32_t event = BIT(31);
	int res;

	skip_if_no_events();

	if ((disp_capabilities.supported_events & event) != 0U) {
		ztest_test_skip();
	}

	res = register_cb(event, &cb_handle);
	zassert_equal(res, -EINVAL, "Unknown event should be rejected with -EINVAL: %d", res);
}

ZTEST(display_callbacks, test_unsupported_event)
{
	uint32_t unsupported = KNOWN_EVENTS & ~disp_capabilities.supported_events;
	int res;

	skip_if_no_events();

	if (unsupported == 0U) {
		ztest_test_skip();
	}

	/* One unsupported event is enough to reject the whole mask */
	unsupported &= -unsupported;
	res = register_cb(disp_capabilities.supported_events | unsupported, &cb_handle);
	zassert_equal(res, -EINVAL, "Unsupported event 0x%x should be rejected with -EINVAL: %d",
		      unsupported, res);
}

ZTEST(display_callbacks, test_double_registration)
{
	uint32_t event = disp_capabilities.supported_events & -disp_capabilities.supported_events;
	int res;

	skip_if_no_events();

	res = register_cb(event, &cb_handle);
	zassert_ok(res, "Callback registration failed: %d", res);

	res = register_cb(event, &cb_handle_2);
	zassert_equal(res, -EBUSY, "Second registration should be rejected with -EBUSY: %d", res);
}

ZTEST(display_callbacks, test_invalid_unregistration)
{
	uint32_t event = disp_capabilities.supported_events & -disp_capabilities.supported_events;
	uint32_t wrong_handle;
	int res;

	skip_if_no_events();

	res = register_cb(event, &cb_handle);
	zassert_ok(res, "Callback registration failed: %d", res);

	wrong_handle = cb_handle + 1U;
	if (wrong_handle == 0U) {
		wrong_handle = 1U;
	}

	res = display_unregister_event_cb(dev, 0U);
	zassert_equal(res, -EINVAL, "Zero handle should be rejected with -EINVAL: %d", res);

	res = display_unregister_event_cb(dev, wrong_handle);
	zassert_equal(res, -EPERM, "Wrong handle should be rejected with -EPERM: %d", res);

	res = display_unregister_event_cb(dev, cb_handle);
	zassert_ok(res, "Failed to unregister callback: %d", res);

	res = display_unregister_event_cb(dev, cb_handle);
	zassert_equal(res, -EPERM, "Double unregister should be rejected with -EPERM: %d", res);
	cb_handle = 0U;
}

ZTEST_SUITE(display_callbacks, NULL, NULL, display_callbacks_before, display_callbacks_after,
	    NULL);
