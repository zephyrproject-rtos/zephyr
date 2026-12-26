/*
 * SPDX-FileCopyrightText: Copyright Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/class/usbd_uvc.h>
#include <zephyr/video/controls.h>
#include <zephyr/ztest.h>

#include <sample_usbd.h>
#include <usbh_ch9.h>
#include <usbh_device.h>
#include <uvc.h>

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

const struct video_format test_formats[] = {
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 640, .height = 480},
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 320, .height = 240},
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 160, .height = 120},
};

const struct device *const uvc_dev = DEVICE_DT_GET(DT_NODELABEL(uvc_device));
const struct device *const video_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_camera));

static struct usbd_context *test_usbd;

USBH_CONTROLLER_DEFINE(test_uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

struct usbh_context *const uhs_ctx = &test_uhs_ctx;

#define UVC_TEST_VC_IFNUM        0
#define UVC_TEST_UNIT_ID_CT      1
#define UVC_TEST_UNIT_ID_SU      2
#define UVC_TEST_UNIT_ID_OT      5
#define UVC_TEST_UNIT_ID_UNKNOWN 0x55

static int uvc_test_vc_get_cur(struct usb_device *const udev, const uint8_t unit_id,
			       const uint8_t selector, uint8_t *const val, const uint16_t len)
{
	const uint8_t bmRequestType = (USB_REQTYPE_DIR_TO_HOST << 7) |
				      (USB_REQTYPE_TYPE_CLASS << 5) |
				      (USB_REQTYPE_RECIPIENT_INTERFACE << 0);
	struct net_buf *buf;
	int ret;

	if (val == NULL) {
		return -EINVAL;
	}

	buf = usbh_xfer_buf_alloc(udev, len);
	zassert_not_null(buf, "Failed to allocate USB transfer buffer");

	ret = usbh_req_setup(udev, bmRequestType, UVC_GET_CUR, selector << 8,
			     (unit_id << 8) | UVC_TEST_VC_IFNUM, len, buf);
	if (ret != 0) {
		goto out;
	}

	if (buf->len != len) {
		ret = -EMSGSIZE;
		goto out;
	}

	memcpy(val, buf->data, len);

out:
	usbh_xfer_buf_free(udev, buf);
	return ret;
}

static uint8_t uvc_test_get_request_error(struct usb_device *const udev)
{
	uint8_t err = 0xff;
	int ret;

	ret = uvc_test_vc_get_cur(udev, 0, UVC_VC_REQUEST_ERROR_CODE_CONTROL, &err, sizeof(err));
	zassert_ok(ret, "Failed to read VC_REQUEST_ERROR_CODE_CONTROL: %d", ret);

	return err;
}

ZTEST(uvc_test, test_virtual_device_virtual_host)
{
	const struct device *uvc_dev;

	uvc_dev = device_get_binding("usbh_uvc_0");
	zassert_not_null(uvc_dev, "No USB host UVC instance available");
	LOG_INF("%s", uvc_dev->name);

	/* TODO: test the video devices here. */
}

ZTEST(uvc_test, test_vc_control_lookup)
{
	struct video_ctrl_query cq = {
		.dev = video_dev,
		.id = VIDEO_CID_EXPOSURE_AUTO,
	};
	struct usb_device *udev;
	uint8_t val = 0xff;
	int ret;

	udev = usbh_device_get_any(uhs_ctx);
	zassert_not_null(udev, "No USB device connected to host");

	/*
	 * Valid unit + supported control: Selector Unit maps UVC_SU_INPUT_SELECT_CONTROL
	 * to VIDEO_CID_TEST_PATTERN, which video_sw_generator implements.
	 */
	ret = uvc_test_vc_get_cur(udev, UVC_TEST_UNIT_ID_SU, UVC_SU_INPUT_SELECT_CONTROL, &val,
				  sizeof(val));
	zassert_ok(ret, "GET_CUR on valid SU control failed: %d", ret);
	zassert_equal(val, 0, "Expected default VIDEO_CID_TEST_PATTERN value 0, got %u", val);
	zassert_equal(uvc_test_get_request_error(udev), 0,
		      "Expected no error after valid VC control request");

	/*
	 * Precondition for the following test case: video_dev must not implement the CID mapped to
	 * UVC_CT_AE_MODE_CONTROL.
	 */
	zassert_not_equal(video_query_ctrl(&cq), 0,
			  "video_dev unexpectedly implements VIDEO_CID_EXPOSURE_AUTO");

	/* Valid unit + mapped selector not implemented by video_dev -> UVC_ERR_INVALID_CONTROL. */
	ret = uvc_test_vc_get_cur(udev, UVC_TEST_UNIT_ID_CT, UVC_CT_AE_MODE_CONTROL, &val,
				  sizeof(val));
	zassert_equal(ret, -EPIPE, "Expected stall (-EPIPE) for unimplemented CT control");
	zassert_equal(uvc_test_get_request_error(udev), UVC_ERR_INVALID_CONTROL,
		      "Expected UVC_ERR_INVALID_CONTROL for unimplemented CT control");

	/* Valid unit + unsupported control selector -> UVC_ERR_INVALID_CONTROL. */
	ret = uvc_test_vc_get_cur(udev, UVC_TEST_UNIT_ID_CT, 0xff, &val, sizeof(val));
	zassert_equal(ret, -EPIPE, "Expected stall (-EPIPE) for unsupported control selector");
	zassert_equal(uvc_test_get_request_error(udev), UVC_ERR_INVALID_CONTROL,
		      "Expected UVC_ERR_INVALID_CONTROL for unsupported selector");

	/* Valid Output Terminal (no controls) -> UVC_ERR_INVALID_CONTROL. */
	/*
	 * Note: Base output terminals do not define bmControls or control selectors (UVC 1.5
	 * Table 3-5 / Table A-10), though companion specs may extend them.
	 */
	ret = uvc_test_vc_get_cur(udev, UVC_TEST_UNIT_ID_OT, 0x01, &val, sizeof(val));
	zassert_equal(ret, -EPIPE, "Expected stall (-EPIPE) for output terminal control request");
	zassert_equal(uvc_test_get_request_error(udev), UVC_ERR_INVALID_CONTROL,
		      "Expected UVC_ERR_INVALID_CONTROL for output terminal");

	/* Non-existent unit ID -> UVC_ERR_INVALID_UNIT. */
	ret = uvc_test_vc_get_cur(udev, UVC_TEST_UNIT_ID_UNKNOWN, 0x01, &val, sizeof(val));
	zassert_equal(ret, -EPIPE, "Expected stall (-EPIPE) for unknown unit ID");
	zassert_equal(uvc_test_get_request_error(udev), UVC_ERR_INVALID_UNIT,
		      "Expected UVC_ERR_INVALID_UNIT for unknown unit ID");
}

void *uvc_test_enable(void)
{
	int ret;

	uvc_device_init(uvc_dev, video_dev);

	for (size_t i = 0; i < ARRAY_SIZE(test_formats); i++) {
		struct video_format fmt = test_formats[i];

		ret = video_estimate_fmt_size(&fmt);
		zassert_ok(ret);

		ret = uvc_device_add_format(uvc_dev, &fmt);
		zassert_ok(ret);
	}

	ret = uvc_device_enable(uvc_dev);
	zassert_ok(ret, "Failed to initialize UVC device class");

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

void uvc_test_shutdown(void *f)
{
	int ret;

	ret = usbd_disable(test_usbd);
	zassert_ok(ret, "Failed to disable device support");

	ret = usbd_shutdown(test_usbd);
	zassert_ok(ret, "Failed to shutdown device support");

	ret = uvc_device_shutdown(uvc_dev);
	zassert_ok(ret, "Failed to shutdown UVC device class");

	LOG_INF("Device support disabled");

	ret = usbh_disable(uhs_ctx);
	zassert_ok(ret, "Failed to disable USB host");

	ret = usbh_shutdown(uhs_ctx);
	zassert_ok(ret, "Failed to shutdown host support");

	LOG_INF("Host controller disabled");
}

ZTEST_SUITE(uvc_test, NULL, uvc_test_enable, NULL, NULL, uvc_test_shutdown);
