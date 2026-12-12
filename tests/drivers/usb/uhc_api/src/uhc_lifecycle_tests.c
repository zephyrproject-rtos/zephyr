/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/usb/usb_ch9.h>

#include "uhc_common.h"
#include "uhc_api_mock.h"

#define UHC_MOCK_FULL   DEVICE_DT_GET(DT_NODELABEL(uhc_mock_full))
#define UHC_MOCK_BUS    DEVICE_DT_GET(DT_NODELABEL(uhc_mock_bus))
#define UHC_MOCK_RST    DEVICE_DT_GET(DT_NODELABEL(uhc_mock_reset_only))
#define UHC_MOCK_PREP   DEVICE_DT_GET(DT_NODELABEL(uhc_mock_prepare_only))
#define UHC_MOCK_NO_BUS DEVICE_DT_GET(DT_NODELABEL(uhc_mock_no_bus))

static struct uhc_event evt_log[16];
static int evt_log_count;
static int ep_request_events;

static int lifecycle_event_cb(const struct device *dev, const struct uhc_event *const event)
{
	ARG_UNUSED(dev);

	if (evt_log_count < (int)ARRAY_SIZE(evt_log)) {
		evt_log[evt_log_count++] = *event;
	}

	if (event->type == UHC_EVT_EP_REQUEST) {
		ep_request_events++;
	}

	return 0;
}

static void evt_log_reset(void)
{
	evt_log_count = 0;
	memset(evt_log, 0, sizeof(evt_log));
}

static void mock_uhc_ready(const struct device *dev)
{
	int err;

	zassert_true(device_is_ready(dev));

	if (!uhc_is_initialized(dev)) {
		err = uhc_init(dev, lifecycle_event_cb, NULL);
		zassert_ok(err);
	}

	if (!uhc_is_enabled(dev)) {
		err = uhc_enable(dev);
		zassert_ok(err);
	}
}

static void *uhc_lifecycle_setup(void)
{
	mock_uhc_ready(UHC_MOCK_FULL);
	return NULL;
}

ZTEST_SUITE(uhc_lifecycle, NULL, uhc_lifecycle_setup, NULL, NULL, NULL);

static struct usb_device root_udev(void)
{
	struct usb_device udev;

	memset(&udev, 0, sizeof(udev));
	udev.level = 1;

	return udev;
}

ZTEST(uhc_lifecycle, test_root_default_split_hooks_success)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);
	int err;

	uhc_api_mock_stats_reset(dev);
	err = uhc_root_default_state_reset(dev, &udev);
	zassert_ok(err);
	zassert_equal(st->root_port_reset_calls, 1);
	zassert_equal(st->device_prepare_calls, 1);
	zassert_equal(st->bus_reset_calls, 0);
	zassert_equal(st->call_order_count, 2);
	zassert_equal(st->call_order[0], UHC_API_MOCK_HOOK_ROOT_PORT_RESET);
	zassert_equal(st->call_order[1], UHC_API_MOCK_HOOK_DEVICE_PREPARE);
}

ZTEST(uhc_lifecycle, test_root_default_root_reset_fails)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	st->root_port_reset_ret = -EIO;

	zassert_equal(uhc_root_default_state_reset(dev, &udev), -EIO);
	zassert_equal(st->root_port_reset_calls, 1);
	zassert_equal(st->device_prepare_calls, 0);
}

ZTEST(uhc_lifecycle, test_root_default_prepare_fails)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	st->device_prepare_ret = -EBUSY;

	zassert_equal(uhc_root_default_state_reset(dev, &udev), -EBUSY);
	zassert_equal(st->root_port_reset_calls, 1);
	zassert_equal(st->device_prepare_calls, 1);
}

ZTEST(uhc_lifecycle, test_root_default_bus_reset_fallback)
{
	const struct device *dev = UHC_MOCK_BUS;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	mock_uhc_ready(dev);
	uhc_api_mock_stats_reset(dev);

	zassert_ok(uhc_root_default_state_reset(dev, &udev));
	zassert_equal(st->bus_reset_calls, 1);
	zassert_equal(st->root_port_reset_calls, 0);
	zassert_equal(st->device_prepare_calls, 0);
}

ZTEST(uhc_lifecycle, test_root_default_reset_only_fallback)
{
	const struct device *dev = UHC_MOCK_RST;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	mock_uhc_ready(dev);
	uhc_api_mock_stats_reset(dev);

	zassert_ok(uhc_root_default_state_reset(dev, &udev));
	zassert_equal(st->bus_reset_calls, 1);
	zassert_equal(st->root_port_reset_calls, 0);
}

ZTEST(uhc_lifecycle, test_root_default_prepare_only_fallback)
{
	const struct device *dev = UHC_MOCK_PREP;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	mock_uhc_ready(dev);
	uhc_api_mock_stats_reset(dev);

	zassert_ok(uhc_root_default_state_reset(dev, &udev));
	zassert_equal(st->bus_reset_calls, 1);
	zassert_equal(st->device_prepare_calls, 0);
}

ZTEST(uhc_lifecycle, test_root_default_not_supported)
{
	const struct device *dev = UHC_MOCK_NO_BUS;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	mock_uhc_ready(dev);
	uhc_api_mock_stats_reset(dev);

	zassert_equal(uhc_root_default_state_reset(dev, &udev), -ENOTSUP);
	zassert_equal(st->bus_reset_calls, 0);
}

ZTEST(uhc_lifecycle, test_root_default_hub_tier_rejected)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct usb_device hub;

	memset(&hub, 0, sizeof(hub));
	udev.hub = &hub;

	zassert_equal(uhc_root_default_state_reset(dev, &udev), -EINVAL);
}

ZTEST(uhc_lifecycle, test_root_default_uninitialized)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();

	zassert_ok(uhc_disable(dev));
	zassert_ok(uhc_shutdown(dev));
	zassert_equal(uhc_root_default_state_reset(dev, &udev), -EPERM);
	mock_uhc_ready(dev);
}

ZTEST(uhc_lifecycle, test_device_address_success)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);
	uint8_t addr;

	uhc_api_mock_stats_reset(dev);
	st->assigned_addr = 17;

	zassert_ok(uhc_device_address(dev, &udev, &addr));
	zassert_equal(addr, 17);
	zassert_equal(st->device_address_calls, 1);
}

ZTEST(uhc_lifecycle, test_device_address_enotsup_virtual)
{
	const struct device *uhc = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));
	struct usb_device udev = root_udev();
	uint8_t addr;

	mock_uhc_ready(uhc);
	zassert_equal(uhc_device_address(uhc, &udev, &addr), -ENOTSUP);
}

ZTEST(uhc_lifecycle, test_device_address_propagates_hcd_error)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);
	uint8_t addr;

	uhc_api_mock_stats_reset(dev);
	st->device_address_ret = -EIO;

	zassert_equal(uhc_device_address(dev, &udev, &addr), -EIO);
}

ZTEST(uhc_lifecycle, test_device_address_uninitialized)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	uint8_t addr;

	zassert_ok(uhc_disable(dev));
	zassert_ok(uhc_shutdown(dev));
	zassert_equal(uhc_device_address(dev, &udev, &addr), -EPERM);
	mock_uhc_ready(dev);
}

ZTEST(uhc_lifecycle, test_device_address_invalid_args)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	uint8_t addr;

	zassert_equal(uhc_device_address(NULL, &udev, &addr), -EINVAL);
	zassert_equal(uhc_device_address(dev, NULL, &addr), -EINVAL);
	zassert_equal(uhc_device_address(dev, &udev, NULL), -EINVAL);
}

ZTEST(uhc_lifecycle, test_submit_event_port)
{
	const struct device *dev = UHC_MOCK_FULL;

	evt_log_reset();
	zassert_ok(uhc_submit_event_port(dev, UHC_EVT_DEV_CONNECTED_HS, 0, 2));
	zassert_equal(evt_log_count, 1);
	zassert_equal(evt_log[0].type, UHC_EVT_DEV_CONNECTED_HS);
	zassert_equal(evt_log[0].port, 2);
}

ZTEST(uhc_lifecycle, test_submit_event_legacy_port_zero)
{
	const struct device *dev = UHC_MOCK_FULL;

	evt_log_reset();
	zassert_ok(uhc_submit_event(dev, UHC_EVT_DEV_REMOVED, -ENODEV));
	zassert_equal(evt_log_count, 1);
	zassert_equal(evt_log[0].port, 0);
	zassert_equal(evt_log[0].type, UHC_EVT_DEV_REMOVED);
}

ZTEST(uhc_lifecycle, test_submit_event_superspeed_port)
{
	const struct device *dev = UHC_MOCK_FULL;

	evt_log_reset();
	zassert_ok(uhc_submit_event_port(dev, UHC_EVT_DEV_CONNECTED_SS, 0, 3));
	zassert_equal(evt_log[0].type, UHC_EVT_DEV_CONNECTED_SS);
	zassert_equal(evt_log[0].port, 3);
}

ZTEST(uhc_lifecycle, test_submit_event_uninitialized)
{
	const struct device *dev = UHC_MOCK_FULL;

	zassert_ok(uhc_disable(dev));
	zassert_ok(uhc_shutdown(dev));
	zassert_equal(uhc_submit_event_port(dev, UHC_EVT_DEV_CONNECTED_FS, 0, 1), -EPERM);
	mock_uhc_ready(dev);
}

ZTEST(uhc_lifecycle, test_endpoints_commit_with_hook)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_endpoints_commit(dev, &udev));
	zassert_equal(st->endpoints_commit_calls, 1);
}

ZTEST(uhc_lifecycle, test_endpoints_commit_hook_error)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	st->endpoints_commit_ret = -EIO;
	zassert_equal(uhc_endpoints_commit(dev, &udev), -EIO);
}

ZTEST(uhc_lifecycle, test_endpoints_commit_missing_hook_virtual)
{
	const struct device *uhc = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));
	struct usb_device udev = root_udev();

	mock_uhc_ready(uhc);
	zassert_ok(uhc_endpoints_commit(uhc, &udev));
}

ZTEST(uhc_lifecycle, test_endpoints_commit_uninitialized)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();

	zassert_ok(uhc_disable(dev));
	zassert_ok(uhc_shutdown(dev));
	zassert_equal(uhc_endpoints_commit(dev, &udev), -EPERM);
	mock_uhc_ready(dev);
}

ZTEST(uhc_lifecycle, test_endpoint_recover_reasons)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_endpoint_recover(dev, &udev, 0x81, UHC_EP_RECOVERY_CLEAR_HALT));
	zassert_equal(st->last_recover_reason, UHC_EP_RECOVERY_CLEAR_HALT);
	zassert_equal(st->last_recover_ep, 0x81);

	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_endpoint_recover(dev, &udev, 0x02, UHC_EP_RECOVERY_TRANSPORT_RESET));
	zassert_equal(st->last_recover_reason, UHC_EP_RECOVERY_TRANSPORT_RESET);
}

ZTEST(uhc_lifecycle, test_endpoint_recover_missing_hook_no_lock)
{
	const struct device *uhc = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));
	struct usb_device udev = root_udev();

	mock_uhc_ready(uhc);
	zassert_ok(uhc_endpoint_recover(uhc, &udev, 0x81, UHC_EP_RECOVERY_CLEAR_HALT));
}

ZTEST(uhc_lifecycle, test_endpoint_recover_hook_error)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	st->endpoint_recover_ret = -ETIMEDOUT;
	zassert_equal(uhc_endpoint_recover(dev, &udev, 0x81, UHC_EP_RECOVERY_CLEAR_HALT),
		      -ETIMEDOUT);
}

ZTEST(uhc_lifecycle, test_device_alloc_and_free_hooks)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_device_alloc(dev, &udev));
	zassert_equal(st->device_alloc_calls, 1);

	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_device_free(dev, &udev));
	zassert_equal(st->device_free_calls, 1);
}

ZTEST(uhc_lifecycle, test_device_free_teardown_when_uninitialized)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	zassert_ok(uhc_disable(dev));
	zassert_ok(uhc_shutdown(dev));
	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_device_free(dev, &udev));
	zassert_equal(st->device_free_calls, 0);
	mock_uhc_ready(dev);
}

ZTEST(uhc_lifecycle, test_device_alloc_uninitialized_hook_present)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	zassert_ok(uhc_disable(dev));
	zassert_ok(uhc_shutdown(dev));
	uhc_api_mock_stats_reset(dev);
	zassert_equal(uhc_device_alloc(dev, &udev), -EPERM);
	zassert_equal(st->device_alloc_calls, 0);
	mock_uhc_ready(dev);
}

ZTEST(uhc_lifecycle, test_device_alloc_uninitialized_hook_absent)
{
	const struct device *uhc = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));
	struct usb_device udev = root_udev();

	mock_uhc_ready(uhc);
	zassert_ok(uhc_disable(uhc));
	zassert_ok(uhc_shutdown(uhc));
	zassert_ok(uhc_device_alloc(uhc, &udev));
	mock_uhc_ready(uhc);
}

ZTEST(uhc_lifecycle, test_device_alloc_failure_then_free)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	st->device_alloc_ret = -EIO;
	zassert_equal(uhc_device_alloc(dev, &udev), -EIO);
	zassert_equal(st->device_alloc_calls, 1);

	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_device_free(dev, &udev));
	zassert_equal(st->device_free_calls, 1);
}

ZTEST(uhc_lifecycle, test_device_free_hook_idempotent)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_device_free(dev, &udev));
	zassert_equal(st->device_free_calls, 1);
	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_device_free(dev, &udev));
	zassert_equal(st->device_free_calls, 1);
}

ZTEST(uhc_lifecycle, test_device_address_output_unchanged_on_failure)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);
	uint8_t assigned_addr = 0xa5;

	uhc_api_mock_stats_reset(dev);
	st->device_address_ret = -EIO;
	zassert_equal(uhc_device_address(dev, &udev, &assigned_addr), -EIO);
	zassert_equal(assigned_addr, 0xa5);
	zassert_equal(st->device_address_calls, 1);
}

ZTEST(uhc_lifecycle, test_endpoint_recover_uninitialized_hook_present)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	zassert_ok(uhc_disable(dev));
	zassert_ok(uhc_shutdown(dev));
	uhc_api_mock_stats_reset(dev);
	zassert_equal(uhc_endpoint_recover(dev, &udev, 0x81, UHC_EP_RECOVERY_CLEAR_HALT), -EPERM);
	zassert_equal(st->endpoint_recover_calls, 0);
	mock_uhc_ready(dev);
}

ZTEST(uhc_lifecycle, test_endpoint_recover_uninitialized_hook_absent)
{
	const struct device *uhc = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));
	struct usb_device udev = root_udev();

	mock_uhc_ready(uhc);
	zassert_ok(uhc_disable(uhc));
	zassert_ok(uhc_shutdown(uhc));
	zassert_ok(uhc_endpoint_recover(uhc, &udev, 0x81, UHC_EP_RECOVERY_CLEAR_HALT));
	mock_uhc_ready(uhc);
}

ZTEST(uhc_lifecycle, test_endpoint_recover_device_wide_ep_zero)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	zassert_ok(uhc_endpoint_recover(dev, &udev, 0, UHC_EP_RECOVERY_TRANSPORT_RESET));
	zassert_equal(st->endpoint_recover_calls, 1);
	zassert_equal(st->last_recover_ep, 0);
	zassert_equal(st->last_recover_reason, UHC_EP_RECOVERY_TRANSPORT_RESET);
}

ZTEST(uhc_lifecycle, test_endpoint_recover_invalid_reason)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct uhc_api_mock_stats *st = uhc_api_mock_stats_get(dev);

	uhc_api_mock_stats_reset(dev);
	zassert_equal(uhc_endpoint_recover(dev, &udev, 0x81, (enum uhc_ep_recovery_reason)99),
		      -EINVAL);
	zassert_equal(st->endpoint_recover_calls, 0);
}

ZTEST(uhc_lifecycle, test_root_default_invalid_args)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();

	zassert_equal(uhc_root_default_state_reset(NULL, &udev), -EINVAL);
	zassert_equal(uhc_root_default_state_reset(dev, NULL), -EINVAL);
}

ZTEST(uhc_lifecycle, test_xfer_return_preserves_error_status)
{
	const struct device *dev = UHC_MOCK_FULL;
	struct usb_device udev = root_udev();
	struct usb_device_descriptor desc = {.bMaxPacketSize0 = 64};
	struct uhc_transfer *xfer;
	int before;

	udev.dev_desc = desc;
	ep_request_events = 0;
	xfer = uhc_xfer_alloc(dev, USB_CONTROL_EP_OUT, &udev, NULL, NULL);
	zassert_not_null(xfer);
	zassert_ok(uhc_ep_enqueue(dev, xfer));

	before = ep_request_events;
	uhc_xfer_return(dev, xfer, -EIO);
	zassert_equal(ep_request_events, before + 1);
}
