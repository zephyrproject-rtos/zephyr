/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/audio/midi.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/class/usbd_midi2.h>

#include <sample_usbd.h>
#include <usbh_ch9.h>
#include <usbh_device.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(usb_midi2_test, LOG_LEVEL_INF);

#define MIDI_IFACE      1U
#define MIDI1_ALTERNATE 0U
#define MIDI2_ALTERNATE 1U

/* midi10 Appendix A: class-specific descriptor values */
#define MIDISTREAMING    0x03U
#define MS_HEADER        0x01U
#define MS_MIDI_IN_JACK  0x02U
#define MS_MIDI_OUT_JACK 0x03U
#define MS_GENERAL       0x01U
#define JACK_EMBEDDED    0x01U
#define MAX_JACK_ID      64U

/* midi20 Appendix A: Group Terminal Block descriptor type */
#define CS_GR_TRM_BLOCK   0x26U
#define GR_TRM_BLOCK_LEN  13U
#define GR_TRM_HEADER_LEN 5U

#define XFER_TIMEOUT K_MSEC(1000)

/* Number of USB-MIDI 1.0 cables on each endpoint in boards/usb_midi.dtsi */
#define OUT_CABLES 3U
#define IN_CABLES  3U

static const struct device *const midi_dev = DEVICE_DT_GET(DT_NODELABEL(usb_midi));

USBH_CONTROLLER_DEFINE(test_uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

K_MSGQ_DEFINE(rx_msgq, sizeof(struct midi_ump), 16, 4);
K_SEM_DEFINE(xfer_done, 0, 1);

static struct usbd_context *test_usbd;
static atomic_t last_status;

static void test_rx_packet_cb(const struct device *dev, const struct midi_ump ump)
{
	/* A full queue shows as a missing UMP in test_expect_rx() */
	if (k_msgq_put(&rx_msgq, &ump, K_NO_WAIT) != 0) {
		LOG_ERR("Rx queue full");
	}
}

static void test_status_changed_cb(const struct device *dev, enum usbd_midi_status status)
{
	atomic_set(&last_status, status);
}

static int test_xfer_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	k_sem_give(&xfer_done);

	return 0;
}

static struct usb_device *test_get_udev(void)
{
	struct usb_device *udev = usbh_device_get_any(&test_uhs_ctx);

	zassert_not_null(udev, "No USB device available");
	zassert_equal(udev->state, USB_STATE_CONFIGURED, "Device is not configured");

	return udev;
}

/* Run one bulk transfer. Send len bytes of data on an OUT endpoint, or receive
 * at most len bytes into data on an IN endpoint. Return the number of bytes
 * transferred.
 */
static size_t test_bulk(struct usb_device *const udev, const uint8_t ep, uint8_t *const data,
			const size_t len)
{
	struct uhc_transfer *xfer;
	struct net_buf *buf;
	size_t xfer_len;

	xfer = usbh_xfer_alloc(udev, ep, test_xfer_cb, NULL);
	zassert_not_null(xfer, "Failed to allocate transfer");

	buf = usbh_xfer_buf_alloc(udev, len);
	zassert_not_null(buf, "Failed to allocate buffer");
	xfer->buf = buf;

	if (USB_EP_DIR_IS_OUT(ep)) {
		net_buf_add_mem(buf, data, len);
	}

	k_sem_reset(&xfer_done);
	zassert_ok(usbh_xfer_enqueue(udev, xfer), "Failed to enqueue transfer");
	zassert_ok(k_sem_take(&xfer_done, XFER_TIMEOUT), "Transfer timeout on ep 0x%02x", ep);
	zassert_ok(xfer->err, "Transfer error on ep 0x%02x", ep);

	/* The host controller pulls the sent bytes from an OUT buffer */
	if (USB_EP_DIR_IS_IN(ep)) {
		xfer_len = buf->len;
		zassert_true(xfer_len <= len, "Received %zu bytes, more than %zu", xfer_len, len);
		memcpy(data, buf->data, xfer_len);
	} else {
		xfer_len = len - buf->len;
	}

	usbh_xfer_buf_free(udev, buf);
	(void)uhc_xfer_unref(xfer);

	return xfer_len;
}

/* Receive exactly len bytes on an IN endpoint, in one or more transfers */
static void test_bulk_in(struct usb_device *const udev, const uint8_t ep, uint8_t *const data,
			 const size_t len)
{
	uint8_t packet[64];
	size_t received = 0U;

	while (received < len) {
		size_t n = test_bulk(udev, ep, packet, sizeof(packet));

		zassert_true(received + n <= len, "Received more than %zu bytes", len);
		memcpy(&data[received], packet, n);
		received += n;
	}
}

/* Find the descriptors of a MIDIStreaming interface alternate setting in the
 * configuration descriptor received by the host. Return the first descriptor
 * after the interface descriptor, and set end to the next interface
 * descriptor or to the end of the configuration.
 */
static const uint8_t *test_find_ms_alt(const struct usb_device *const udev, const uint8_t alt,
				       const uint8_t **const end)
{
	const struct usb_cfg_descriptor *cfg_desc = udev->cfg_desc;
	const uint8_t *cfg = udev->cfg_desc;
	const size_t total = sys_le16_to_cpu(cfg_desc->wTotalLength);
	const uint8_t *start = NULL;

	*end = &cfg[total];
	for (size_t i = cfg[0]; i < total; i += cfg[i]) {
		const struct usb_if_descriptor *if_desc = (const void *)&cfg[i];

		zassert_true(cfg[i] >= 2U && (i + cfg[i]) <= total, "Malformed descriptor");
		if (if_desc->bDescriptorType != USB_DESC_INTERFACE) {
			continue;
		}

		if (start != NULL) {
			*end = &cfg[i];
			break;
		}

		if (if_desc->bInterfaceSubClass == MIDISTREAMING &&
		    if_desc->bAlternateSetting == alt) {
			start = &cfg[i + cfg[i]];
		}
	}

	zassert_not_null(start, "No MIDIStreaming alternate %u", alt);

	return start;
}

/* Get the addresses of the bulk endpoints of the USB-MIDI 1.0 alternate */
static void test_get_eps(const struct usb_device *const udev, uint8_t *const ep_out,
			 uint8_t *const ep_in)
{
	const uint8_t *end;
	const uint8_t *p = test_find_ms_alt(udev, MIDI1_ALTERNATE, &end);

	*ep_out = 0U;
	*ep_in = 0U;
	for (; p < end; p += p[0]) {
		const struct usb_ep_descriptor *ep = (const void *)p;

		if (ep->bDescriptorType != USB_DESC_ENDPOINT) {
			continue;
		}

		if (USB_EP_DIR_IS_IN(ep->bEndpointAddress)) {
			*ep_in = ep->bEndpointAddress;
		} else {
			*ep_out = ep->bEndpointAddress;
		}
	}

	zassert_not_equal(*ep_out, 0U, "No bulk OUT endpoint");
	zassert_not_equal(*ep_in, 0U, "No bulk IN endpoint");
}

static void test_expect_status(const enum usbd_midi_status expected)
{
	/* Allow the device time to handle a bus event */
	k_msleep(50);

	zassert_equal(usbd_midi_get_status(midi_dev), expected);
	zassert_equal(atomic_get(&last_status), expected);
}

static void test_select_alt(struct usb_device *const udev, const uint8_t alt)
{
	const enum usbd_midi_status expected =
		(alt == MIDI2_ALTERNATE) ? USBD_MIDI_STATUS_MIDI2 : USBD_MIDI_STATUS_MIDI1;

	zassert_ok(usbh_device_interface_set(udev, MIDI_IFACE, alt, false),
		   "Failed to select alternate %u", alt);
	zassert_equal(usbd_midi_get_status(midi_dev), expected);
	zassert_equal(atomic_get(&last_status), expected);
}

static void test_expect_rx(const struct midi_ump *const expected, const size_t count)
{
	struct midi_ump ump;

	for (size_t i = 0; i < count; i++) {
		zassert_ok(k_msgq_get(&rx_msgq, &ump, XFER_TIMEOUT), "UMP %zu not received", i);
		for (size_t w = 0; w < UMP_NUM_WORDS(expected[i]); w++) {
			zassert_equal(ump.data[w], expected[i].data[w],
				      "UMP %zu word %zu: 0x%08x != 0x%08x", i, w, ump.data[w],
				      expected[i].data[w]);
		}
	}

	zassert_equal(k_msgq_num_used_get(&rx_msgq), 0U, "Unexpected UMP received");
}

ZTEST(usbd_midi2, test_midi1_descriptors)
{
	struct usb_device *udev = test_get_udev();
	uint8_t jack_subtype[MAX_JACK_ID] = {0};
	uint8_t jack_type[MAX_JACK_ID] = {0};
	uint8_t jack_source[MAX_JACK_ID] = {0};
	const struct usb_desc_header *header;
	uint8_t last_ep = 0U;
	size_t n_assoc_out = 0U;
	size_t n_assoc_in = 0U;
	const uint8_t *end;
	const uint8_t *start = test_find_ms_alt(udev, MIDI1_ALTERNATE, &end);
	const uint8_t *p;

	/* midi10 6.1.2.1 and Appendix B.4.2: wTotalLength covers the
	 * class-specific interface header and all descriptors after it,
	 * including the bulk endpoint descriptors.
	 */
	zassert_equal(start[1], USB_DESC_CS_INTERFACE);
	zassert_equal(start[2], MS_HEADER);
	zassert_equal(sys_get_le16(&start[3]), 0x0100U, "Wrong bcdMSC");
	zassert_equal(sys_get_le16(&start[5]), end - start, "Wrong wTotalLength");

	for (p = start + start[0]; p < end; p += p[0]) {
		header = (const void *)p;

		if (header->bDescriptorType == USB_DESC_ENDPOINT) {
			last_ep = ((const struct usb_ep_descriptor *)p)->bEndpointAddress;
			continue;
		}

		if (header->bDescriptorType == USB_DESC_CS_INTERFACE) {
			/* bJackID is unique, bNrInputPins is 1 for OUT jacks */
			zassert_true(p[2] == MS_MIDI_IN_JACK || p[2] == MS_MIDI_OUT_JACK);
			zassert_true(p[4] > 0U && p[4] < MAX_JACK_ID);
			zassert_equal(jack_subtype[p[4]], 0U, "Duplicate jack ID %u", p[4]);
			jack_subtype[p[4]] = p[2];
			jack_type[p[4]] = p[3];
			if (p[2] == MS_MIDI_OUT_JACK) {
				zassert_equal(p[5], 1U, "Wrong bNrInputPins");
				jack_source[p[4]] = p[6];
			}
			continue;
		}

		zassert_equal(header->bDescriptorType, USB_DESC_CS_ENDPOINT,
			      "Unexpected descriptor type 0x%02x", header->bDescriptorType);
		zassert_equal(p[2], MS_GENERAL);
		zassert_equal(p[0], 4U + p[3], "Wrong bLength of CS endpoint descriptor");

		/* The OUT endpoint is associated with embedded IN jacks, the
		 * IN endpoint with embedded OUT jacks.
		 */
		for (uint8_t i = 0; i < p[3]; i++) {
			uint8_t id = p[4 + i];

			zassert_true(id < MAX_JACK_ID);
			zassert_equal(jack_type[id], JACK_EMBEDDED, "Jack %u not embedded", id);
			if (USB_EP_DIR_IS_IN(last_ep)) {
				zassert_equal(jack_subtype[id], MS_MIDI_OUT_JACK);
				n_assoc_in++;
			} else {
				zassert_equal(jack_subtype[id], MS_MIDI_IN_JACK);
				n_assoc_out++;
			}
		}
	}

	zassert_equal(n_assoc_out, OUT_CABLES);
	zassert_equal(n_assoc_in, IN_CABLES);

	/* Each OUT jack takes its input from an IN jack of the other type */
	for (uint8_t id = 0; id < MAX_JACK_ID; id++) {
		if (jack_subtype[id] != MS_MIDI_OUT_JACK) {
			continue;
		}

		zassert_equal(jack_subtype[jack_source[id]], MS_MIDI_IN_JACK,
			      "Jack %u source is not an IN jack", id);
		zassert_not_equal(jack_type[jack_source[id]], jack_type[id],
				  "Jack %u source has the same jack type", id);
	}

	/* The USB-MIDI 2.0 alternate has only the class-specific header */
	start = test_find_ms_alt(udev, MIDI2_ALTERNATE, &end);
	zassert_equal(start[1], USB_DESC_CS_INTERFACE);
	zassert_equal(start[2], MS_HEADER);
	zassert_equal(sys_get_le16(&start[3]), 0x0200U, "Wrong bcdMSC");
	zassert_equal(sys_get_le16(&start[5]), start[0], "Wrong wTotalLength");
}

ZTEST(usbd_midi2, test_midi1_host_to_device)
{
	struct usb_device *udev = test_get_udev();
	uint8_t ep_out;
	uint8_t ep_in;
	/* Cable numbers 0, 1 and 2 map to groups 0, 5 and 7 */
	uint8_t events[] = {
		0x09, 0x90, 0x3C, 0x64, /* CN 0 Note On */
		0x1C, 0xC5, 0x12, 0x7F, /* CN 1 Program Change, padding not zero */
		0x39, 0x90, 0x40, 0x40, /* CN 3 is not mapped and is dropped */
		0x2F, 0xF8, 0x00, 0x00, /* CN 2 single byte Timing Clock */
		0x15, 0xF6, 0x00, 0x00, /* CN 1 Tune Request */
		0x24, 0xF0, 0x01, 0x02, /* CN 2 SysEx start */
		0x24, 0x03, 0x04, 0x05, /* CN 2 SysEx continue */
		0x26, 0x06, 0xF7, 0x00, /* CN 2 SysEx end with 2 bytes */
		0x07, 0xF0, 0x7E, 0xF7, /* CN 0 complete SysEx in one event */
	};
	const struct midi_ump expected[] = {
		UMP_MIDI1_CHANNEL_VOICE(0, UMP_MIDI_NOTE_ON, 0, 0x3C, 0x64),
		UMP_MIDI1_CHANNEL_VOICE(5, UMP_MIDI_PROGRAM_CHANGE, 5, 0x12, 0x00),
		UMP_SYS_RT_COMMON(7, UMP_SYS_TIMING_CLOCK, 0, 0),
		UMP_SYS_RT_COMMON(5, UMP_SYS_TUNE_REQUEST, 0, 0),
		{.data = {0x37120102U, 0x00000000U}},
		{.data = {0x37230304U, 0x05000000U}},
		{.data = {0x37310600U, 0x00000000U}},
		{.data = {0x30017E00U, 0x00000000U}},
	};

	test_select_alt(udev, MIDI1_ALTERNATE);
	test_get_eps(udev, &ep_out, &ep_in);

	zassert_equal(test_bulk(udev, ep_out, events, sizeof(events)), sizeof(events));
	test_expect_rx(expected, ARRAY_SIZE(expected));
}

ZTEST(usbd_midi2, test_midi1_device_to_host)
{
	struct usb_device *udev = test_get_udev();
	uint8_t ep_out;
	uint8_t ep_in;
	uint8_t received[32];
	/* Cable numbers 0, 1 and 2 map to groups 0, 2 and 7 */
	const struct midi_ump ump[] = {
		UMP_MIDI1_CHANNEL_VOICE(2, UMP_MIDI_NOTE_OFF, 3, 0x40, 0x10),
		/* Program Change with a reserved byte that is not zero */
		{.data = {0x20C01234U}},
		UMP_SYS_RT_COMMON(7, UMP_SYS_TIMING_CLOCK, 0, 0),
		/* SysEx in two UMPs; the sixth byte waits for the second UMP */
		{.data = {0x37160102U, 0x03040506U}},
		{.data = {0x37310700U, 0x00000000U}},
		/* Complete SysEx with two bytes */
		{.data = {0x30027E7FU, 0x00000000U}},
	};
	const uint8_t expected[] = {
		0x18, 0x83, 0x40, 0x10, /* CN 1 Note Off */
		0x0C, 0xC0, 0x12, 0x00, /* CN 0 Program Change, padding zero */
		0x2F, 0xF8, 0x00, 0x00, /* CN 2 single byte Timing Clock */
		0x24, 0xF0, 0x01, 0x02, /* CN 2 SysEx start */
		0x24, 0x03, 0x04, 0x05, /* CN 2 SysEx continue */
		0x27, 0x06, 0x07, 0xF7, /* CN 2 SysEx end with 3 bytes */
		0x04, 0xF0, 0x7E, 0x7F, /* CN 0 SysEx start */
		0x05, 0xF7, 0x00, 0x00, /* CN 0 SysEx end with 1 byte */
	};
	const struct midi_ump no_cable =
		UMP_MIDI1_CHANNEL_VOICE(5, UMP_MIDI_NOTE_ON, 0, 0x3C, 0x64);
	const struct midi_ump not_7bit = {.data = {0x30028000U, 0x00000000U}};

	BUILD_ASSERT(sizeof(received) == sizeof(expected));

	test_select_alt(udev, MIDI1_ALTERNATE);
	test_get_eps(udev, &ep_out, &ep_in);

	/* Group 5 has no IN cable */
	zassert_equal(usbd_midi_send(midi_dev, no_cable), -ENOTSUP);
	/* USB-MIDI 1.0 cannot carry SysEx data bytes above 0x7F */
	zassert_equal(usbd_midi_send(midi_dev, not_7bit), -EINVAL);

	for (size_t i = 0; i < ARRAY_SIZE(ump); i++) {
		zassert_ok(usbd_midi_send(midi_dev, ump[i]), "Failed to send UMP %zu", i);
	}

	test_bulk_in(udev, ep_in, received, sizeof(received));
	zassert_mem_equal(received, expected, sizeof(expected));
}

ZTEST(usbd_midi2, test_midi2)
{
	struct usb_device *udev = test_get_udev();
	const uint8_t bmRequestType =
		(USB_REQTYPE_DIR_TO_HOST << 7) | USB_REQTYPE_RECIPIENT_INTERFACE;
	const uint16_t wValue = (CS_GR_TRM_BLOCK << 8) | MIDI2_ALTERNATE;
	/* Block types in boards/usb_midi.dtsi: bidirectional, input only,
	 * bidirectional, output only, bidirectional
	 */
	const uint8_t blk_type[] = {0x00, 0x01, 0x00, 0x02, 0x00};
	const uint8_t blk_group[] = {0, 2, 3, 5, 7};
	const uint8_t blk_num_groups[] = {1, 1, 2, 1, 1};
	const struct midi_ump ump_out[] = {
		{.data = {0x40903C00U, 0xC0000000U}},
		{.data = {0x30027E7FU, 0x00000000U}},
	};
	const struct midi_ump ump_in = {.data = {0x40803C00U, 0x12340000U}};
	uint8_t data[16];
	struct net_buf *buf;
	uint8_t ep_out;
	uint8_t ep_in;

	test_select_alt(udev, MIDI2_ALTERNATE);
	test_get_eps(udev, &ep_out, &ep_in);

	/* midi20 6: Group Terminal Block descriptors request */
	buf = usbh_xfer_buf_alloc(udev, UINT8_MAX);
	zassert_not_null(buf, "Failed to allocate buffer");
	zassert_ok(k_mutex_lock(&udev->mutex, K_MSEC(200)));
	zassert_ok(usbh_req_setup(udev, bmRequestType, USB_SREQ_GET_DESCRIPTOR, wValue, MIDI_IFACE,
				  UINT8_MAX, buf));
	k_mutex_unlock(&udev->mutex);

	zassert_equal(buf->len, GR_TRM_HEADER_LEN + ARRAY_SIZE(blk_type) * GR_TRM_BLOCK_LEN);
	zassert_equal(sys_get_le16(&buf->data[3]), buf->len, "Wrong wTotalLength");
	for (size_t i = 0; i < ARRAY_SIZE(blk_type); i++) {
		const uint8_t *blk = &buf->data[GR_TRM_HEADER_LEN + i * GR_TRM_BLOCK_LEN];

		zassert_equal(blk[0], GR_TRM_BLOCK_LEN);
		zassert_equal(blk[1], CS_GR_TRM_BLOCK);
		zassert_equal(blk[3], i + 1U, "Wrong bGrpTrmBlkID");
		zassert_equal(blk[4], blk_type[i], "Wrong bGrpTrmBlkType");
		zassert_equal(blk[5], blk_group[i], "Wrong nGroupTrm");
		zassert_equal(blk[6], blk_num_groups[i], "Wrong nNumGroupTrm");
	}
	usbh_xfer_buf_free(udev, buf);

	/* UMPs pass unchanged in both directions, as little-endian words */
	for (size_t i = 0; i < ARRAY_SIZE(ump_out); i++) {
		sys_put_le32(ump_out[i].data[0], &data[8 * i]);
		sys_put_le32(ump_out[i].data[1], &data[8 * i + 4]);
	}
	zassert_equal(test_bulk(udev, ep_out, data, sizeof(data)), sizeof(data));
	test_expect_rx(ump_out, ARRAY_SIZE(ump_out));

	zassert_ok(usbd_midi_send(midi_dev, ump_in));
	test_bulk_in(udev, ep_in, data, 8U);
	zassert_equal(sys_get_le32(&data[0]), ump_in.data[0]);
	zassert_equal(sys_get_le32(&data[4]), ump_in.data[1]);

	test_select_alt(udev, MIDI1_ALTERNATE);
}

ZTEST(usbd_midi2, test_suspend)
{
	struct usb_device *udev = test_get_udev();
	const struct midi_ump ump = UMP_MIDI1_CHANNEL_VOICE(0, UMP_MIDI_NOTE_ON, 0, 0x3C, 0x64);
	uint8_t data[4];
	uint8_t ep_out;
	uint8_t ep_in;

	test_select_alt(udev, MIDI2_ALTERNATE);
	test_get_eps(udev, &ep_out, &ep_in);

	zassert_ok(uhc_bus_suspend(test_uhs_ctx.dev));
	test_expect_status(USBD_MIDI_STATUS_DISABLED);
	zassert_equal(usbd_midi_send(midi_dev, ump), -EIO);

	/* The alternate does not change while the device is suspended */
	zassert_ok(uhc_bus_resume(test_uhs_ctx.dev));
	test_expect_status(USBD_MIDI_STATUS_MIDI2);
	zassert_ok(usbd_midi_send(midi_dev, ump));
	test_bulk_in(udev, ep_in, data, sizeof(data));
	zassert_equal(sys_get_le32(data), ump.data[0]);

	test_select_alt(udev, MIDI1_ALTERNATE);
}

ZTEST(usbd_midi2, test_set_configuration)
{
	struct usb_device *udev = test_get_udev();

	test_select_alt(udev, MIDI2_ALTERNATE);

	/* Set Configuration selects the default alternate */
	zassert_ok(k_mutex_lock(&udev->mutex, K_MSEC(200)));
	zassert_ok(usbh_req_set_cfg(udev, udev->actual_cfg));
	k_mutex_unlock(&udev->mutex);
	test_expect_status(USBD_MIDI_STATUS_MIDI1);

	test_select_alt(udev, MIDI1_ALTERNATE);
}

static void *usb_test_enable(void)
{
	static const struct usbd_midi_ops ops = {
		.rx_packet_cb = test_rx_packet_cb,
		.status_changed_cb = test_status_changed_cb,
	};
	int ret;

	usbd_midi_set_ops(midi_dev, &ops);

	ret = usbh_init(&test_uhs_ctx);
	zassert_ok(ret, "Failed to initialize USB host");

	ret = usbh_enable(&test_uhs_ctx);
	zassert_ok(ret, "Failed to enable USB host");

	ret = uhc_bus_reset(test_uhs_ctx.dev);
	zassert_ok(ret, "Failed to signal bus reset");

	ret = uhc_bus_resume(test_uhs_ctx.dev);
	zassert_ok(ret, "Failed to signal bus resume");

	ret = uhc_sof_enable(test_uhs_ctx.dev);
	zassert_ok(ret, "Failed to enable SoF generator");

	test_usbd = sample_usbd_setup_device(NULL);
	zassert_not_null(test_usbd, "Failed to setup USB device");

	ret = usbd_init(test_usbd);
	zassert_ok(ret, "Failed to initialize device support");

	ret = usbd_enable(test_usbd);
	zassert_ok(ret, "Failed to enable device support");

	/* Allow the host time to reset and configure the device. */
	k_msleep(200);

	return NULL;
}

static void usb_test_before(void *f)
{
	/* Do not let a failed test leave UMPs for the next test */
	k_msgq_purge(&rx_msgq);
}

static void usb_test_shutdown(void *f)
{
	int ret;

	ret = usbd_disable(test_usbd);
	zassert_ok(ret, "Failed to disable device support");

	ret = usbd_shutdown(test_usbd);
	zassert_ok(ret, "Failed to shutdown device support");

	ret = usbh_disable(&test_uhs_ctx);
	zassert_ok(ret, "Failed to disable USB host");

	ret = usbh_shutdown(&test_uhs_ctx);
	zassert_ok(ret, "Failed to shutdown USB host");
}

ZTEST_SUITE(usbd_midi2, NULL, usb_test_enable, usb_test_before, NULL, usb_test_shutdown);
