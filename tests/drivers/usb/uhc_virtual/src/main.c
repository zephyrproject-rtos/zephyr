/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * This test runs the virtual host controller against a device on the virtual
 * bus that answers each request as its script says. When the device holds a
 * reply, the host starts new frames while the request is pending: it must
 * neither send the request again nor lose the transfer or return it twice.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>

#include "uvb.h"

#define DEVICE_ADDR 1U
#define MPS0        8U
#define BULK_IN_EP  0x81U
#define INT_IN_EP   0x82U
#define EP_MPS      64U

/* The frame period of the host for a full-speed device, 1 ms in whole ticks */
#define FRAME_TICKS     k_ms_to_ticks_ceil32(1U)
/* While the device holds a reply, the host starts at least two frames */
#define HOLD_TIME       K_TICKS(3U * FRAME_TICKS)
#define XFER_TIME_LIMIT K_TICKS(100U * FRAME_TICKS)

#define HOLD    true
#define NO_HOLD false

/* A request that the device expects, and its reply */
struct device_step {
	enum uvb_request request;
	uint8_t ep;
	/* Reply after HOLD_TIME */
	bool hold;
	enum uvb_reply reply;
	/* The bytes of a SETUP or OUT request, or the data of an IN reply */
	const void *data;
	size_t length;
};

#define SETUP_STEP(_hold, _setup)                                                                  \
	{                                                                                          \
		.request = UVB_REQUEST_SETUP,                                                      \
		.ep = USB_CONTROL_EP_OUT,                                                          \
		.hold = _hold,                                                                     \
		.reply = UVB_REPLY_ACK,                                                            \
		.data = &(_setup),                                                                 \
		.length = sizeof(_setup),                                                          \
	}

#define DATA_STEP(_ep, _hold, _reply, _data, _length)                                              \
	{                                                                                          \
		.request = UVB_REQUEST_DATA,                                                       \
		.ep = _ep,                                                                         \
		.hold = _hold,                                                                     \
		.reply = _reply,                                                                   \
		.data = _data,                                                                     \
		.length = _length,                                                                 \
	}

static const struct device *const uhc_dev = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));

/* The script of the device, how far it got, and the requests it did not expect */
static const struct device_step *script;
static unsigned int script_len;
static unsigned int steps_done;
static unsigned int unexpected;

/* The transfer of a case, how often it came back, and errors the host reported */
static struct uhc_transfer *test_xfer;
static unsigned int xfer_returns;
static unsigned int host_errors;
static K_SEM_DEFINE(xfer_done, 0, K_SEM_MAX_LIMIT);
static K_SEM_DEFINE(connected, 0, 1);

/* The device as the host knows it */
static struct usb_ep_descriptor bulk_in_desc = {
	.bLength = sizeof(struct usb_ep_descriptor),
	.bDescriptorType = USB_DESC_ENDPOINT,
	.bEndpointAddress = BULK_IN_EP,
	.bmAttributes = USB_EP_TYPE_BULK,
	.wMaxPacketSize = sys_cpu_to_le16(EP_MPS),
};

static struct usb_ep_descriptor int_in_desc = {
	.bLength = sizeof(struct usb_ep_descriptor),
	.bDescriptorType = USB_DESC_ENDPOINT,
	.bEndpointAddress = INT_IN_EP,
	.bmAttributes = USB_EP_TYPE_INTERRUPT,
	.wMaxPacketSize = sys_cpu_to_le16(EP_MPS),
	.bInterval = 1U,
};

static struct usb_device udev = {
	.addr = DEVICE_ADDR,
	.dev_desc.bMaxPacketSize0 = MPS0,
	.ep_in[USB_EP_GET_IDX(BULK_IN_EP)].desc = &bulk_in_desc,
	.ep_in[USB_EP_GET_IDX(INT_IN_EP)].desc = &int_in_desc,
};

/* SET_CONFIGURATION, a request without a data stage */
static const struct usb_setup_packet set_configuration = {
	.bRequest = USB_SREQ_SET_CONFIGURATION,
	.wValue = sys_cpu_to_le16(1U),
};

/* The data the device sends to the host */
static const uint8_t in_data[12] = {
	0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
};

static void device_notify(const void *const priv, const enum uvb_event_type type, const void *data);

static struct uvb_node device_node = {
	.name = "test_device",
	.notify = device_notify,
};

static bool step_matches(const struct device_step *const step, const struct uvb_packet *const pkt)
{
	if (pkt->addr != DEVICE_ADDR || pkt->request != step->request || pkt->ep != step->ep) {
		return false;
	}

	if (USB_EP_DIR_IS_IN(pkt->ep)) {
		/* An IN request brings room for the data, not data */
		return true;
	}

	return pkt->length == step->length &&
	       (step->length == 0U || memcmp(pkt->data, step->data, step->length) == 0);
}

/* Called by the virtual bus on the system work queue, where the host controller also runs */
static void device_notify(const void *const priv, const enum uvb_event_type type, const void *data)
{
	struct uvb_packet *const pkt = (struct uvb_packet *)data;

	ARG_UNUSED(priv);

	if (type != UVB_EVT_REQUEST) {
		return;
	}

	if (steps_done >= script_len || !step_matches(&script[steps_done], pkt)) {
		if (unexpected == 0U) {
			TC_PRINT("First unexpected request: %s on 0x%02x, after %u expected\n",
				 pkt->request == UVB_REQUEST_SETUP ? "SETUP" : "data",
				 (unsigned int)pkt->ep, steps_done);
		}

		unexpected++;
		pkt->reply = UVB_REPLY_NACK;
	} else {
		const struct device_step *const step = &script[steps_done];

		steps_done++;

		if (step->hold) {
			/*
			 * The frame timer of the host expires meanwhile. The host
			 * handles these frames after the bus's work item that called
			 * this function has returned, and before the reply.
			 */
			k_sleep(HOLD_TIME);
		}

		if (step->reply == UVB_REPLY_ACK && USB_EP_DIR_IS_IN(pkt->ep)) {
			pkt->length = MIN(pkt->length, step->length);
			if (pkt->length > 0U) {
				memcpy(pkt->data, step->data, pkt->length);
			}
		}

		pkt->reply = step->reply;
	}

	if (uvb_reply_pkt(&device_node, pkt) != 0) {
		TC_PRINT("The device failed to reply\n");
	}
}

static int host_event(const struct device *dev, const struct uhc_event *const event)
{
	ARG_UNUSED(dev);

	switch (event->type) {
	case UHC_EVT_DEV_CONNECTED_FS:
		k_sem_give(&connected);
		break;
	case UHC_EVT_EP_REQUEST:
		xfer_returns++;
		k_sem_give(&xfer_done);
		break;
	case UHC_EVT_ERROR:
		if (host_errors == 0U) {
			TC_PRINT("First host controller error: %d\n", event->status);
		}

		host_errors++;
		break;
	default:
		break;
	}

	return 0;
}

/* Run a transfer and check that the device got exactly the requests of its script */
static void run_transfer(struct uhc_transfer *const xfer, const struct device_step *const steps,
			 const unsigned int count)
{
	test_xfer = xfer;
	script = steps;
	script_len = count;

	zassert_ok(uhc_ep_enqueue(uhc_dev, xfer));

	/* The checks below tell whether, and how often, the transfer came back */
	(void)k_sem_take(&xfer_done, XFER_TIME_LIMIT);
	/* Two more frames, in which a request sent after the end of the transfer would come */
	k_sleep(K_TICKS(2U * FRAME_TICKS));

	zassert_equal(unexpected, 0U, "The device got %u requests that it did not expect",
		      unexpected);
	zassert_equal(steps_done, script_len, "The device got %u of %u requests", steps_done,
		      script_len);
	zassert_equal(xfer_returns, 1U, "The transfer came back %u times", xfer_returns);
	zassert_ok(xfer->err, "The transfer failed with %d", xfer->err);
	zassert_equal(host_errors, 0U, "The host controller reported %u errors", host_errors);
}

static void check_in_data(const struct uhc_transfer *const xfer)
{
	zassert_equal(xfer->buf->len, sizeof(in_data), "The host got %u bytes",
		      (unsigned int)xfer->buf->len);
	zassert_mem_equal(xfer->buf->data, in_data, sizeof(in_data));
}

/* The baseline: every reply comes at once. The cases run in the order of their names. */
ZTEST(uhc_virtual, test_01_control_no_hold)
{
	static const struct device_step steps[] = {
		SETUP_STEP(NO_HOLD, set_configuration),
		DATA_STEP(USB_CONTROL_EP_IN, NO_HOLD, UVB_REPLY_ACK, NULL, 0U),
	};
	struct uhc_transfer *const xfer =
		uhc_xfer_alloc(uhc_dev, USB_CONTROL_EP_OUT, &udev, NULL, NULL);

	zassert_not_null(xfer);
	memcpy(xfer->setup_pkt, &set_configuration, sizeof(set_configuration));

	run_transfer(xfer, steps, ARRAY_SIZE(steps));
}

/* A control transfer without a data stage, both replies held */
ZTEST(uhc_virtual, test_02_control_held)
{
	static const struct device_step steps[] = {
		SETUP_STEP(HOLD, set_configuration),
		DATA_STEP(USB_CONTROL_EP_IN, HOLD, UVB_REPLY_ACK, NULL, 0U),
	};
	struct uhc_transfer *const xfer =
		uhc_xfer_alloc(uhc_dev, USB_CONTROL_EP_OUT, &udev, NULL, NULL);

	zassert_not_null(xfer);
	memcpy(xfer->setup_pkt, &set_configuration, sizeof(set_configuration));

	run_transfer(xfer, steps, ARRAY_SIZE(steps));
}

/* A control transfer with IN data in two packets, every reply held */
ZTEST(uhc_virtual, test_03_control_in_held)
{
	static const struct usb_setup_packet get_descriptor = {
		.bmRequestType = USB_REQTYPE_DIR_TO_HOST << 7,
		.bRequest = USB_SREQ_GET_DESCRIPTOR,
		.wValue = sys_cpu_to_le16(USB_DESC_DEVICE << 8),
		.wLength = sys_cpu_to_le16(sizeof(in_data)),
	};
	static const struct device_step steps[] = {
		SETUP_STEP(HOLD, get_descriptor),
		DATA_STEP(USB_CONTROL_EP_IN, HOLD, UVB_REPLY_ACK, &in_data[0], MPS0),
		DATA_STEP(USB_CONTROL_EP_IN, HOLD, UVB_REPLY_ACK, &in_data[MPS0],
			  sizeof(in_data) - MPS0),
		DATA_STEP(USB_CONTROL_EP_OUT, HOLD, UVB_REPLY_ACK, NULL, 0U),
	};
	struct uhc_transfer *const xfer = uhc_xfer_alloc_with_buf(uhc_dev, USB_CONTROL_EP_IN, &udev,
								  NULL, NULL, sizeof(in_data));

	zassert_not_null(xfer);
	memcpy(xfer->setup_pkt, &get_descriptor, sizeof(get_descriptor));

	run_transfer(xfer, steps, ARRAY_SIZE(steps));
	check_in_data(xfer);
}

/* A bulk IN transfer, three NACKs and then the data, every reply held */
ZTEST(uhc_virtual, test_04_bulk_in_nack_held)
{
	static const struct device_step steps[] = {
		DATA_STEP(BULK_IN_EP, HOLD, UVB_REPLY_NACK, NULL, 0U),
		DATA_STEP(BULK_IN_EP, HOLD, UVB_REPLY_NACK, NULL, 0U),
		DATA_STEP(BULK_IN_EP, HOLD, UVB_REPLY_NACK, NULL, 0U),
		DATA_STEP(BULK_IN_EP, HOLD, UVB_REPLY_ACK, in_data, sizeof(in_data)),
	};
	struct uhc_transfer *const xfer =
		uhc_xfer_alloc_with_buf(uhc_dev, BULK_IN_EP, &udev, NULL, NULL, EP_MPS);

	zassert_not_null(xfer);

	run_transfer(xfer, steps, ARRAY_SIZE(steps));
	check_in_data(xfer);
}

#define INT_IN_NACK(i, _) DATA_STEP(INT_IN_EP, NO_HOLD, UVB_REPLY_NACK, NULL, 0U)

/*
 * An interrupt IN transfer, due in every frame. Its first request is held, so
 * the transfer is still in progress when the next frames start, and each of
 * them counts it as its first transfer. Fifteen more requests, answered at once
 * with a NACK, use up the sixteen transfers that a frame allows, as long as
 * they are handled within one frame period: the transfer then gets its next
 * request only in a later frame, and only if it is still due there. A driver
 * that leaves the start frame of the transfer in progress in the past sends
 * that request only after the frame number has wrapped around, and the case
 * fails by its time limit.
 */
ZTEST(uhc_virtual, test_05_interrupt_in_full_frame)
{
	static const struct device_step steps[] = {
		DATA_STEP(INT_IN_EP, HOLD, UVB_REPLY_NACK, NULL, 0U),
		LISTIFY(15, INT_IN_NACK, (,)),
		DATA_STEP(INT_IN_EP, NO_HOLD, UVB_REPLY_ACK, in_data, sizeof(in_data)),
	};
	struct uhc_transfer *const xfer =
		uhc_xfer_alloc_with_buf(uhc_dev, INT_IN_EP, &udev, NULL, NULL, EP_MPS);

	zassert_not_null(xfer);

	run_transfer(xfer, steps, ARRAY_SIZE(steps));
	check_in_data(xfer);
}

static void *uhc_virtual_setup(void)
{
	zassert_true(device_is_ready(uhc_dev), "The host controller is not ready");
	zassert_ok(uvb_subscribe(DT_NODE_FULL_NAME(DT_NODELABEL(zephyr_uhc0)), &device_node));
	zassert_ok(uhc_init(uhc_dev, host_event, NULL));
	zassert_ok(uhc_enable(uhc_dev));

	/* A full-speed device connects, and the host starts its frames */
	zassert_ok(
		uvb_to_host(&device_node, UVB_EVT_DEVICE_ACT, INT_TO_POINTER(UVB_DEVICE_ACT_FS)));
	zassert_ok(k_sem_take(&connected, XFER_TIME_LIMIT), "The device did not connect");

	return NULL;
}

static void uhc_virtual_before(void *fixture)
{
	ARG_UNUSED(fixture);

	script = NULL;
	script_len = 0U;
	steps_done = 0U;
	unexpected = 0U;
	xfer_returns = 0U;
	host_errors = 0U;
	k_sem_reset(&xfer_done);
}

static void uhc_virtual_after(void *fixture)
{
	struct uhc_transfer *const xfer = test_xfer;

	ARG_UNUSED(fixture);

	if (xfer == NULL) {
		return;
	}

	test_xfer = NULL;

	if (xfer_returns == 0U && xfer->queued != 0U) {
		/* The host controller returns a cancelled transfer at the next frame */
		(void)uhc_ep_dequeue(uhc_dev, xfer);
		if (k_sem_take(&xfer_done, XFER_TIME_LIMIT) != 0) {
			/* The host controller still holds the transfer: leave it there */
			return;
		}
	}

	if (xfer->buf != NULL) {
		uhc_xfer_buf_free(uhc_dev, xfer->buf);
	}

	(void)uhc_xfer_free(uhc_dev, xfer);
}

ZTEST_SUITE(uhc_virtual, NULL, uhc_virtual_setup, uhc_virtual_before, uhc_virtual_after, NULL);
