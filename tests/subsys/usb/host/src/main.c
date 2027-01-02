/*
 * SPDX-FileCopyrightText: Copyright Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/logging/log.h>
#include <sample_usbd.h>

#include <usbh_ch9.h>
#include <usbh_class.h>
#include <usbh_class_api.h>
#include <usbh_desc.h>
#include <usbh_device.h>
#include <usbh_host.h>

#include <usbh_test_common.h>

LOG_MODULE_REGISTER(usbh_test, LOG_LEVEL_INF);

static const struct usbh_class_filter filter_rules_vid_pid[] = {
	{
		.vid = FOO_TEST_VID,
		.pid = FOO_TEST_PID,
		.flags = USBH_CLASS_MATCH_VID_PID,
	},
	{0},
};

static const struct usbh_class_filter filter_rules_triple[] = {
	{
		.class = FOO_TEST_CLASS,
		.sub = FOO_TEST_SUB,
		.proto = FOO_TEST_PROTO,
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
	},
	{0},
};

static const struct usbh_class_filter filter_rules_either[] = {
	{
		.class = FOO_TEST_CLASS,
		.sub = FOO_TEST_SUB,
		.proto = FOO_TEST_PROTO,
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
	},
	{
		.vid = FOO_TEST_VID,
		.pid = FOO_TEST_PID,
		.flags = USBH_CLASS_MATCH_VID_PID,
	},
	{0},
};

static const struct usbh_class_filter filter_rules_empty[] = {
	{0},
};

static const struct usbh_class_filter filter_invalid_triple = {
	.vid = FOO_TEST_VID,
	.pid = FOO_TEST_PID,
};

static const struct usbh_class_filter filter_invalid_vid_triple = {
	.vid = FOO_TEST_VID + 1,
	.pid = FOO_TEST_PID,
};

static const struct usbh_class_filter filter_invalid_pid_triple = {
	.vid = FOO_TEST_VID,
	.pid = FOO_TEST_PID + 1,
};

static const struct usbh_class_filter filter_valid = {
	.vid = FOO_TEST_VID,
	.pid = FOO_TEST_PID,
	.class = FOO_TEST_CLASS,
	.sub = FOO_TEST_SUB,
	.proto = FOO_TEST_PROTO,
};

static const struct usbh_class_filter filter_invalid_vid = {
	.vid = FOO_TEST_VID + 1,
	.pid = FOO_TEST_PID,
	.class = FOO_TEST_CLASS,
	.sub = FOO_TEST_SUB,
	.proto = FOO_TEST_PROTO,
};

static const struct usbh_class_filter filter_invalid_pid = {
	.vid = FOO_TEST_VID,
	.pid = FOO_TEST_PID + 1,
	.class = FOO_TEST_CLASS,
	.sub = FOO_TEST_SUB,
	.proto = FOO_TEST_PROTO,
};

ZTEST(usbh_test, test_class_matching)
{
	/* Invalid code triple */

	zassert(usbh_class_is_matching(NULL, &filter_invalid_triple),
		"Filtering on NULL rules should match");

	zassert(!usbh_class_is_matching(filter_rules_empty, &filter_invalid_triple),
		"Filtering on empty rules should not match");

	zassert(!usbh_class_is_matching(filter_rules_vid_pid, &filter_invalid_vid_triple),
		"Filtering on invalid VID + invalid code triple should not match");

	zassert(!usbh_class_is_matching(filter_rules_vid_pid, &filter_invalid_pid_triple),
		"Filtering on invalid PID + invalid code triple should not match");

	zassert(usbh_class_is_matching(filter_rules_vid_pid, &filter_invalid_triple),
		"Filtering on valid VID:PID + invalid code triple (ignored) should match");

	zassert(!usbh_class_is_matching(filter_rules_triple, &filter_invalid_triple),
		"Filtering on valid VID:PID (ignored) + invalid code triple should not match");

	zassert(usbh_class_is_matching(filter_rules_either, &filter_invalid_triple),
		"Filtering on valid VID:PID + invalid code triple should match");

	zassert(!usbh_class_is_matching(filter_rules_either, &filter_invalid_pid_triple),
		"Filtering on invalid VID:PID + invalid code triple should not match");

	zassert(!usbh_class_is_matching(filter_rules_either, &filter_invalid_pid_triple),
		"Filtering on invalid VID:PID + invalid code triple should not match");

	/* Valid code triple */

	zassert(usbh_class_is_matching(filter_rules_vid_pid, &filter_valid),
		"Filtering on valid VID:PID + valid code triple (ignored) should match");

	zassert(!usbh_class_is_matching(filter_rules_vid_pid, &filter_invalid_vid),
		"Filtering on invalid VID + valid code triple (ignored) should not match");

	zassert(!usbh_class_is_matching(filter_rules_vid_pid, &filter_invalid_pid),
		"Filtering on invalid PID + valid code triple (ignored) should not match");

	zassert(usbh_class_is_matching(filter_rules_triple, &filter_invalid_pid),
		"Filtering on invalid PID (ignored) + valid code triple should match");

	zassert(usbh_class_is_matching(filter_rules_triple, &filter_invalid_vid),
		"Filtering on invalid VID (ignored) + valid code triple should match");

	zassert(usbh_class_is_matching(filter_rules_either, &filter_invalid_pid),
		"Filtering on invalid PID + valid code triple should match");

	zassert(usbh_class_is_matching(filter_rules_either, &filter_valid),
		"Filtering on valid VID:PID + valid code triple should match");
}

ZTEST(usbh_test, test_get_next_desc)
{
	const struct usb_device *udev;
	const struct usb_desc_header *desc;

	udev = usbh_device_get_any(uhs_ctx);
	zassert_not_null(udev);

	desc = udev->cfg_desc;
	zassert_not_null(desc);

	/* #0 cfg */
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_CONFIGURATION);
	desc = usbh_desc_get_next(desc);

	/* #1 if0 */
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_INTERFACE);
	desc = usbh_desc_get_next(desc);

	/* #1 if0_1 */
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_INTERFACE);
	desc = usbh_desc_get_next(desc);

	/* #2 if0_1_out_ep */
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_ENDPOINT);
	desc = usbh_desc_get_next(desc);

	/* #3 if0_1_in_ep */
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_ENDPOINT);
	desc = usbh_desc_get_next(desc);

	/* #4 if0_1_int_out_ep */
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_ENDPOINT);
	desc = usbh_desc_get_next(desc);

	/* #5 if0_1_int_in_ep */
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_ENDPOINT);
	desc = usbh_desc_get_next(desc);

	if (IS_ENABLED(CONFIG_USBD_LOOPBACK_ENABLE_ISO)) {
		/* #6 if0_0_iso_in_ep */
		zassert_not_null(desc);
		zassert_equal(desc->bDescriptorType, USB_DESC_ENDPOINT);
		desc = usbh_desc_get_next(desc);

		/* #7 if2_0_iso_out_ep */
		zassert_not_null(desc);
		zassert_equal(desc->bDescriptorType, USB_DESC_ENDPOINT);
		desc = usbh_desc_get_next(desc);
	}

	/* #14 nil_desc */
	zassert_is_null(desc);
}

ZTEST(usbh_test, test_get_types)
{
	const struct usb_desc_header *desc;
	struct usb_device *udev;
	int err;

	udev = usbh_device_get_any(uhs_ctx);
	zassert_not_null(udev);

	/* if0 */
	desc = usbh_desc_get_iface(udev, 0);
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_INTERFACE);
	zassert_equal(((struct usb_if_descriptor *)desc)->bInterfaceNumber, 0);

	err = usbh_device_interface_set(udev, 0, 1, false);
	zassert_ok(err, "Failed to set interface alternate");

	/* if0_out_ep */
	desc = usbh_desc_get_endpoint(udev, 0x01);
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_ENDPOINT);
	zassert_equal(((struct usb_ep_descriptor *)desc)->bEndpointAddress, 0x01);

	/* if0_in_ep */
	desc = usbh_desc_get_endpoint(udev, 0x81);
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_ENDPOINT);
	zassert_equal(((struct usb_ep_descriptor *)desc)->bEndpointAddress, 0x81);
}

ZTEST(usbh_test, test_get_next_function)
{
	const struct usb_device *udev;
	const struct usb_desc_header *desc;

	udev = usbh_device_get_any(uhs_ctx);
	zassert_not_null(udev);

	desc = udev->cfg_desc;
	zassert_not_null(desc);

	/* #1 Interface descriptor */
	desc = usbh_desc_get_next_function(desc);
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_INTERFACE);

	/* end */
	desc = usbh_desc_get_next_function(desc);
	zassert_is_null(desc);
}

#define TEST_XFER_COUNT 4U

static struct uhc_transfer *done_xfers[TEST_XFER_COUNT];
static int64_t done_ticks[TEST_XFER_COUNT];
static unsigned int done_count;
static K_SEM_DEFINE(done_sem, 0, K_SEM_MAX_LIMIT);

static int test_xfer_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	ARG_UNUSED(udev);

	if (done_count < TEST_XFER_COUNT) {
		done_xfers[done_count] = xfer;
		done_ticks[done_count] = k_uptime_ticks();
	}

	done_count++;
	k_sem_give(&done_sem);

	return 0;
}

/* Queue transfers on the interrupt OUT endpoint, all of them in the same frame */
static void queue_interrupt_xfers(const bool cancel)
{
	struct usb_device *const udev = usbh_device_get_any(uhs_ctx);
	struct uhc_transfer *test_xfers[TEST_XFER_COUNT];
	const struct usb_desc_header *desc;
	uint8_t ep = 0;

	zassert_not_null(udev);
	zassert_ok(usbh_device_interface_set(udev, 0, 1, false));

	for (desc = udev->cfg_desc; desc != NULL; desc = usbh_desc_get_next(desc)) {
		const struct usb_ep_descriptor *const ep_desc = (const void *)desc;

		if (desc->bDescriptorType == USB_DESC_ENDPOINT &&
		    ep_desc->bmAttributes == USB_EP_TYPE_INTERRUPT &&
		    USB_EP_DIR_IS_OUT(ep_desc->bEndpointAddress)) {
			ep = ep_desc->bEndpointAddress;
			break;
		}
	}

	zassert_not_equal(ep, 0, "No interrupt OUT endpoint");

	done_count = 0;
	k_sem_reset(&done_sem);

	for (unsigned int i = 0; i < TEST_XFER_COUNT; i++) {
		struct net_buf *const buf = usbh_xfer_buf_alloc(udev, 1);

		zassert_not_null(buf);
		net_buf_add_u8(buf, i);
		test_xfers[i] = usbh_xfer_alloc(udev, ep, test_xfer_cb, NULL);
		zassert_not_null(test_xfers[i]);
		zassert_ok(usbh_xfer_buf_add(udev, test_xfers[i], buf));
	}

	k_sched_lock();

	for (unsigned int i = 0; i < TEST_XFER_COUNT; i++) {
		zassert_ok(usbh_xfer_enqueue(udev, test_xfers[i]));
	}

	for (unsigned int i = 0; cancel && i < TEST_XFER_COUNT; i++) {
		zassert_ok(usbh_xfer_dequeue(udev, test_xfers[i]));
	}

	k_sched_unlock();

	for (unsigned int i = 0; i < TEST_XFER_COUNT; i++) {
		zassert_ok(k_sem_take(&done_sem, K_SECONDS(1)), "Only %u transfers came back", i);
	}

	for (unsigned int i = 0; i < TEST_XFER_COUNT; i++) {
		zassert_equal_ptr(done_xfers[i], test_xfers[i], "Transfer %u is out of order", i);
		zassert_equal(test_xfers[i]->err, cancel ? -ECONNRESET : 0);
		usbh_xfer_buf_free(udev, test_xfers[i]->buf);
		(void)uhc_xfer_unref(test_xfers[i]);
	}
}

ZTEST(usbh_test, test_queued_transfers)
{
	queue_interrupt_xfers(false);

	/* An interval apart from each other */
	for (unsigned int i = 2; i < TEST_XFER_COUNT; i++) {
		zassert_equal(done_ticks[i] - done_ticks[i - 1], done_ticks[1] - done_ticks[0]);
	}

	zassert_true(done_ticks[1] > done_ticks[0]);
}

ZTEST(usbh_test, test_cancelled_transfers)
{
	queue_interrupt_xfers(true);

	/* All of them with the next frame */
	zassert_equal(done_ticks[TEST_XFER_COUNT - 1], done_ticks[0]);
}

static struct usbd_context *test_usbd;

USBH_CONTROLLER_DEFINE(test_uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

struct usbh_context *const uhs_ctx = &test_uhs_ctx;

void *usbh_test_enable(void)
{
	int ret;

	ret = usbh_init(uhs_ctx);
	zassert_ok(ret, "Failed to initialize USB host");

	ret = usbh_enable(uhs_ctx);
	zassert_ok(ret, "Failed to enable USB host");

	ret = uhc_bus_reset(uhs_ctx->dev);
	zassert_ok(ret, "Failed to signal bus reset");

	ret = uhc_bus_resume(uhs_ctx->dev);
	zassert_ok(ret, "Failed to signal bus resume");

	ret = uhc_sof_enable(uhs_ctx->dev);
	zassert_ok(ret, "Failed to enable SoF generator");

	LOG_INF("Host controller enabled");

	test_usbd = sample_usbd_setup_device(NULL);
	zassert_not_null(test_usbd, "Failed to setup USB device");

	ret = usbd_init(test_usbd);
	zassert_ok(ret, "Failed to initialize device support");

	ret = usbd_enable(test_usbd);
	zassert_ok(ret, "Failed to enable device support");

	LOG_INF("Device support enabled");

	/* Allow the host time to reset the device. */
	k_msleep(200);

	return NULL;
}

void usbh_test_shutdown(void *f)
{
	int ret;

	ret = usbd_disable(test_usbd);
	zassert_ok(ret, "Failed to disable device support");

	ret = usbd_shutdown(test_usbd);
	zassert_ok(ret, "Failed to shutdown device support");

	LOG_INF("Device support disabled");

	ret = usbh_disable(uhs_ctx);
	zassert_ok(ret, "Failed to disable USB host");

	ret = usbh_shutdown(uhs_ctx);
	zassert_ok(ret, "Failed to shutdown host support");

	LOG_INF("Host controller disabled");
}

ZTEST_SUITE(usbh_test, NULL, usbh_test_enable, NULL, NULL, usbh_test_shutdown);
