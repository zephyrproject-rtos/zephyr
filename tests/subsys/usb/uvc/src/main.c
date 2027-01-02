/*
 * SPDX-FileCopyrightText: Copyright Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/class/usbd_uvc.h>
#include <zephyr/video/video.h>
#include <zephyr/ztest.h>
#include <sample_usbd.h>
#include <usbh_ch9.h>
#include <usbh_device.h>
#include <uvc.h>

#include "../../../../../drivers/video/video_common.h"

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

const struct video_format test_formats[] = {
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 640, .height = 480},
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 320, .height = 240},
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 160, .height = 120},
};

const struct device *const uvc_dev = DEVICE_DT_GET(DT_NODELABEL(uvc_device));
const struct device *const video_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_camera));

ZTEST(uvc_test, test_virtual_device_virtual_host)
{
	const struct device *uvc_dev;

	uvc_dev = device_get_binding("usbh_uvc_0");
	zassert_not_null(uvc_dev, "No USB host UVC instance available");
	LOG_INF("%s", uvc_dev->name);

	/* TODO: test the video devices here. */
}

static struct usbd_context *test_usbd;

USBH_CONTROLLER_DEFINE(test_uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

struct usbh_context *const uhs_ctx = &test_uhs_ctx;

#define UVC_TEST_VS_IFNUM 1

/* Send one request of the VideoStreaming probe and commit negotiation, as a host does */
static int uvc_test_vs_request(struct usb_device *const udev, const uint8_t request,
			       const uint8_t selector, struct uvc_probe *const probe)
{
	const bool to_host = (request != UVC_SET_CUR);
	const uint8_t bmRequestType =
		((to_host ? USB_REQTYPE_DIR_TO_HOST : USB_REQTYPE_DIR_TO_DEVICE) << 7) |
		(USB_REQTYPE_TYPE_CLASS << 5) | (USB_REQTYPE_RECIPIENT_INTERFACE << 0);
	struct net_buf *buf;
	int ret;

	buf = usbh_xfer_buf_alloc(udev, sizeof(*probe));
	zassert_not_null(buf, "Failed to allocate USB transfer buffer");

	if (!to_host) {
		net_buf_add_mem(buf, probe, sizeof(*probe));
	}

	ret = usbh_req_setup(udev, bmRequestType, request, selector << 8, UVC_TEST_VS_IFNUM,
			     sizeof(*probe), buf);
	if (ret != 0) {
		goto out;
	}

	if (to_host) {
		if (buf->len != sizeof(*probe)) {
			ret = -EMSGSIZE;
			goto out;
		}

		memcpy(probe, buf->data, sizeof(*probe));
	}

out:
	usbh_xfer_buf_free(udev, buf);
	return ret;
}

/* Get the address of the bulk IN endpoint out of what the host enumerated */
static uint8_t uvc_test_get_bulk_in(const struct usb_device *const udev)
{
	const struct usb_ep_descriptor *desc;

	for (size_t i = 1; i < ARRAY_SIZE(udev->ep_in); i++) {
		desc = udev->ep_in[i].desc;
		if (desc != NULL &&
		    (desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) == USB_EP_TYPE_BULK) {
			return desc->bEndpointAddress;
		}
	}

	return 0;
}

/*
 * A bulk streaming interface has a single alternate setting, so a host cannot stop the stream
 * with SET_INTERFACE. Linux and Windows send CLEAR_FEATURE(ENDPOINT_HALT) to the bulk endpoint
 * instead. The class must then hand every video buffer back to the application, which
 * otherwise has no buffer left to queue the first frame of the next stream.
 *
 * The host side only issues control requests and never reads the bulk endpoint. This is the
 * state a host leaves the device in when its reader stops in the middle of a frame.
 *
 * Not covered: the payload the device sends first once a host reads the next stream.
 */
ZTEST(uvc_test, test_bulk_stream_stop)
{
	struct video_buffer *vbufs[CONFIG_VIDEO_BUFFER_POOL_NUM_MAX];
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_INPUT};
	struct video_buffer *vbuf = NULL;
	struct usb_device *udev;
	struct uvc_probe probe;
	size_t returned = 0;
	uint8_t ep;
	int ret;

	udev = usbh_device_get_any(uhs_ctx);
	zassert_not_null(udev, "No USB device connected to host");

	ep = uvc_test_get_bulk_in(udev);
	zassert_not_equal(ep, 0, "No bulk IN endpoint found on the device");

	/* Start the stream as a host does, by committing the settings the device proposes */
	ret = uvc_test_vs_request(udev, UVC_GET_CUR, UVC_VS_PROBE_CONTROL, &probe);
	zassert_ok(ret, "GET_CUR on the probe control failed: %d", ret);

	ret = uvc_test_vs_request(udev, UVC_SET_CUR, UVC_VS_COMMIT_CONTROL, &probe);
	zassert_ok(ret, "SET_CUR on the commit control failed: %d", ret);

	ret = video_get_format(uvc_dev, &fmt);
	zassert_ok(ret, "The stream did not start: %d", ret);

	for (size_t i = 0; i < ARRAY_SIZE(vbufs); i++) {
		vbufs[i] = video_buffer_aligned_alloc(fmt.size, CONFIG_VIDEO_BUFFER_POOL_ALIGN,
						      K_NO_WAIT);
		zassert_not_null(vbufs[i], "Failed to allocate video buffer %zu", i);

		vbufs[i]->type = VIDEO_BUF_TYPE_INPUT;
		vbufs[i]->bytesused = fmt.size;

		ret = video_enqueue(uvc_dev, vbufs[i]);
		zassert_ok(ret, "Failed to enqueue video buffer %zu: %d", i, ret);
	}

	/* Nothing reads the endpoint, so the frame in flight keeps the buffers with the class */
	ret = video_dequeue(uvc_dev, &vbuf, K_MSEC(100));
	zassert_equal(ret, -EAGAIN, "A video buffer came back while the stream was running");

	ret = usbh_req_clear_sfs_halt(udev, ep);
	zassert_ok(ret, "CLEAR_FEATURE(ENDPOINT_HALT) on endpoint 0x%02x failed: %d", ep, ret);

	for (size_t i = 0; i < ARRAY_SIZE(vbufs); i++) {
		ret = video_dequeue(uvc_dev, &vbuf, K_MSEC(100));
		zassert_ok(ret, "Video buffer %zu of %zu did not come back after the stop: %d",
			   i + 1, ARRAY_SIZE(vbufs), ret);

		for (size_t j = 0; j < ARRAY_SIZE(vbufs); j++) {
			if (vbufs[j] == vbuf) {
				vbufs[j] = NULL;
				returned++;
			}
		}

		ret = video_buffer_release(vbuf);
		zassert_ok(ret, "Failed to release a video buffer: %d", ret);
	}

	zassert_equal(returned, ARRAY_SIZE(vbufs), "Only %zu of %zu queued buffers came back",
		      returned, ARRAY_SIZE(vbufs));

	ret = video_dequeue(uvc_dev, &vbuf, K_MSEC(100));
	zassert_equal(ret, -EAGAIN, "A video buffer came back twice");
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
