/* main.c - Bluetooth Classic HID Device (Mouse) sample */

/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/types.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/classic/classic.h>
#include <zephyr/bluetooth/classic/hid_device.h>
#include <zephyr/bluetooth/classic/sdp.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/input/input.h>
#include <zephyr/settings/settings.h>
#include <zephyr/usb/class/hid.h>

#define HID_PROFILE_VERSION     0x0101U
#define HID_PARSER_VERSION      0x0111U
#define HID_DEVICE_SUBCLASS     0x80U /* Pointing device (mouse) */
#define HID_DEVICE_COUNTRY_CODE 0x21U
#define HID_PSM_CONTROL         0x0011U
#define HID_PSM_INTERRUPT       0x0013U

#define HID_LANG_ID_ENGLISH 0x0409U
#define HID_LANG_ID_OFFSET  0x0100U

#define HID_SUPERVISION_TIMEOUT  1000U
#define HID_SSR_HOST_MAX_LATENCY 240U
#define HID_SSR_HOST_MIN_TIMEOUT 0U

/* Byte indices and length of the Report Protocol mouse input report. The
 * layout matches HID_MOUSE_REPORT_DESC() below: buttons + X + Y + wheel. That
 * descriptor declares no Report ID, so Report Protocol reports carry no ID
 * byte. Boot Protocol is different, see HID_BOOT_MOUSE_* below.
 */
enum mouse_report_idx {
	MOUSE_BTN_REPORT_IDX = 0,
	MOUSE_X_REPORT_IDX = 1,
	MOUSE_Y_REPORT_IDX = 2,
	MOUSE_WHEEL_REPORT_IDX = 3,
	MOUSE_REPORT_COUNT = 4,
};

#define MOUSE_BTN_LEFT  0U
#define MOUSE_BTN_RIGHT 1U

/* Boot Protocol Mode mouse report. Unlike Report Protocol, the HID spec
 * (v1.1.2, 3.3.2 and Table 3.15) mandates a leading Report ID for boot
 * reports: a mouse boot report is 4 octets, Report ID 2 followed by the
 * standard 3-octet boot report (buttons + X + Y). Every report sent in Boot
 * Protocol Mode, over GET_REPORT or asynchronously on the Interrupt channel,
 * must include this Report ID.
 */
#define HID_BOOT_MOUSE_REPORT_ID  0x02U
#define HID_BOOT_MOUSE_REPORT_LEN 4U

NET_BUF_POOL_FIXED_DEFINE(hid_tx_pool, 2, BT_L2CAP_BUF_SIZE(CONFIG_BT_L2CAP_TX_MTU),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

/* Input reports built by the input callback and sent from the main thread.
 * The input callback must not block, so it only queues the report, and the
 * main thread waits for a TX buffer instead. This is the arrangement of the
 * USB hid-mouse sample.
 *
 * Each report is tagged with the HID session it was built for, and the main
 * thread drops a report whose session has ended, so that a report is never
 * sent to a later connection.
 */
struct mouse_msg {
	uint32_t session;
	uint8_t report[MOUSE_REPORT_COUNT];
};

#define MOUSE_REPORT_QUEUE_LEN 4U
K_MSGQ_DEFINE(mouse_msgq, sizeof(struct mouse_msg), MOUSE_REPORT_QUEUE_LEN, 4);

/* HID callbacks run in the Bluetooth RX workqueue and the reports are sent
 * from the main thread. The input callback runs in the input subsystem thread
 * with CONFIG_INPUT_MODE_THREAD, and in the context of the input driver with
 * CONFIG_INPUT_MODE_SYNCHRONOUS. hid_lock serializes the HID session state
 * and the button state below between them: the HID callbacks update the
 * session state, the input callback updates the button state, and the main
 * thread holds the lock while building and sending a report, so a report is
 * never built for one session and sent on another. As a mutex, it can only be
 * taken from a thread, so an input driver that reports from an ISR needs
 * CONFIG_INPUT_MODE_THREAD. Nothing blocks while the lock is held: the PDU is
 * allocated before taking it and bt_hid_device_input_report() only queues the
 * buffer, so a thread waits on the lock only briefly.
 */
static K_MUTEX_DEFINE(hid_lock);

static struct bt_hid_device *default_hid;

/* Incremented for each HID session, see struct mouse_msg */
static uint32_t hid_session;

/* Protocol mode negotiated with the host. The HID spec defaults to Report
 * Protocol Mode, and there is no API to query the stack, so the application
 * tracks the mode itself from the Set_Protocol callback. The host may send
 * Set_Protocol as soon as the Control channel is open, before the Interrupt
 * channel and the connected callback, so the mode is only reset when the
 * session ends.
 */
static bool hid_boot_mode;

/* Current state of the mouse buttons, so that GET_REPORT reports what the
 * Interrupt channel reports would carry.
 */
static uint8_t mouse_buttons;

/* Deferred Virtual Cable Unplug bookkeeping, see hid_vc_unplug_cb() */
static bool vcu_unplug_pending;
static bt_addr_t vcu_peer;

/* Standard mouse report descriptor from the HID class helpers. It declares
 * two buttons and relative X/Y/wheel with no Report ID, matching the input
 * report built in send_mouse_report().
 */
static const uint8_t mouse_descriptor[] = HID_MOUSE_REPORT_DESC(2);

/* clang-format off */
static struct bt_sdp_attribute hid_attrs[] = {
	BT_SDP_NEW_SERVICE,
	BT_SDP_LIST(
		BT_SDP_ATTR_SVCLASS_ID_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 3),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
			BT_SDP_ARRAY_16(BT_SDP_HID_SVCLASS)
		}
		)
	),
	BT_SDP_LIST(
		BT_SDP_ATTR_PROTO_DESC_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 13),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 6),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
				BT_SDP_ARRAY_16(BT_SDP_PROTO_L2CAP)
			},
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UINT16),
				BT_SDP_ARRAY_16(HID_PSM_CONTROL)
			}
			)
		},
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 3),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
				BT_SDP_ARRAY_16(BT_SDP_PROTO_HID)
			}
			)
		},
		)
	),
	BT_SDP_LIST(
		BT_SDP_ATTR_PROFILE_DESC_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 8),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 6),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
				BT_SDP_ARRAY_16(BT_SDP_HID_SVCLASS)
			},
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UINT16),
				BT_SDP_ARRAY_16(HID_PROFILE_VERSION)
			}
			)
		}
		)
	),
	BT_SDP_LIST(
		BT_SDP_ATTR_ADD_PROTO_DESC_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 15),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 13),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 6),
				BT_SDP_DATA_ELEM_LIST(
				{
					BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
					BT_SDP_ARRAY_16(BT_SDP_PROTO_L2CAP)
				},
				{
					BT_SDP_TYPE_SIZE(BT_SDP_UINT16),
					BT_SDP_ARRAY_16(HID_PSM_INTERRUPT)
				}
				)
			},
			{
				BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 3),
				BT_SDP_DATA_ELEM_LIST(
				{
					BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
					BT_SDP_ARRAY_16(BT_SDP_PROTO_HID)
				}
				)
			}
			)
		}
		)
	),
	BT_SDP_SERVICE_NAME("HID Mouse"),
	{
		BT_SDP_ATTR_HID_PARSER_VERSION,
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT16), BT_SDP_ARRAY_16(HID_PARSER_VERSION) }
	},
	{
		BT_SDP_ATTR_HID_DEVICE_SUBCLASS,
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT8), BT_SDP_ARRAY_8(HID_DEVICE_SUBCLASS) }
	},
	{
		BT_SDP_ATTR_HID_COUNTRY_CODE,
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT8), BT_SDP_ARRAY_8(HID_DEVICE_COUNTRY_CODE) }
	},
	{
		BT_SDP_ATTR_HID_VIRTUAL_CABLE,
		{ BT_SDP_TYPE_SIZE(BT_SDP_BOOL), BT_SDP_ARRAY_8(0x01) }
	},
	/* The sample never pages the host: it stays page scannable and waits for
	 * the host to (re)connect, so it does not claim device-initiated
	 * reconnection.
	 */
	{
		BT_SDP_ATTR_HID_RECONNECT_INITIATE,
		{ BT_SDP_TYPE_SIZE(BT_SDP_BOOL), BT_SDP_ARRAY_8(0x00) }
	},
	BT_SDP_LIST(
		BT_SDP_ATTR_HID_DESCRIPTOR_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ16, sizeof(mouse_descriptor) + 8),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ16, sizeof(mouse_descriptor) + 5),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UINT8),
				BT_SDP_ARRAY_8(0x22),
			},
			{
				BT_SDP_TYPE_SIZE_VAR(BT_SDP_TEXT_STR16, sizeof(mouse_descriptor)),
				mouse_descriptor,
			}
			)
		}
		)
	),
	BT_SDP_LIST(
		BT_SDP_ATTR_HID_LANG_ID_BASE_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 8),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 6),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UINT16),
				BT_SDP_ARRAY_16(HID_LANG_ID_ENGLISH),
			},
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UINT16),
				BT_SDP_ARRAY_16(HID_LANG_ID_OFFSET),
			}
			),
		}
		)
	),
	{
		BT_SDP_ATTR_HID_BOOT_DEVICE,
		{ BT_SDP_TYPE_SIZE(BT_SDP_BOOL), BT_SDP_ARRAY_8(0x01) }
	},
	/* Neither battery reporting nor remote wake of a suspended host is
	 * implemented by this sample.
	 */
	{
		BT_SDP_ATTR_HID_BATTERY_POWER,
		{ BT_SDP_TYPE_SIZE(BT_SDP_BOOL), BT_SDP_ARRAY_8(0x00) }
	},
	{
		BT_SDP_ATTR_HID_REMOTE_WAKEUP,
		{ BT_SDP_TYPE_SIZE(BT_SDP_BOOL), BT_SDP_ARRAY_8(0x00) }
	},
	/* Page scan stays enabled while no host is connected */
	{
		BT_SDP_ATTR_HID_NORMALLY_CONNECTABLE,
		{ BT_SDP_TYPE_SIZE(BT_SDP_BOOL), BT_SDP_ARRAY_8(0x01) }
	},
	{
		BT_SDP_ATTR_HID_SUPERVISION_TIMEOUT,
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT16), BT_SDP_ARRAY_16(HID_SUPERVISION_TIMEOUT) }
	},
	{
		BT_SDP_ATTR_HID_SSR_HOST_MAX_LATENCY,
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT16), BT_SDP_ARRAY_16(HID_SSR_HOST_MAX_LATENCY) }
	},
	{
		BT_SDP_ATTR_HID_SSR_HOST_MIN_TIMEOUT,
		{ BT_SDP_TYPE_SIZE(BT_SDP_UINT16), BT_SDP_ARRAY_16(HID_SSR_HOST_MIN_TIMEOUT) }
	},
};
/* clang-format on */

static struct bt_sdp_record hid_rec = BT_SDP_RECORD(hid_attrs);

static void send_mouse_report(const struct mouse_msg *msg)
{
	const uint8_t *report = msg->report;
	struct net_buf *buf;
	int err;

	/* Allocate before taking hid_lock: the allocation waits for a free
	 * buffer, which must not keep the HID callbacks waiting for the lock.
	 */
	buf = bt_hid_device_create_pdu(&hid_tx_pool);
	if (buf == NULL) {
		printk("Failed to allocate HID PDU\n");
		return;
	}

	(void)k_mutex_lock(&hid_lock, K_FOREVER);

	/* The session the report was built for may have ended meanwhile */
	if ((default_hid == NULL) || (msg->session != hid_session)) {
		(void)k_mutex_unlock(&hid_lock);
		net_buf_unref(buf);
		return;
	}

	/* Report Protocol sends buttons + X + Y + wheel with no Report ID. Boot
	 * Protocol prepends Report ID 2 and drops the wheel byte, so it carries
	 * the ID plus buttons + X + Y (HID spec v1.1.2, 3.3.2).
	 */
	if (hid_boot_mode) {
		(void)net_buf_add_u8(buf, HID_BOOT_MOUSE_REPORT_ID);
		(void)net_buf_add_mem(buf, report, HID_BOOT_MOUSE_REPORT_LEN - 1U);
	} else {
		(void)net_buf_add_mem(buf, report, MOUSE_REPORT_COUNT);
	}

	err = bt_hid_device_input_report(default_hid, buf);

	(void)k_mutex_unlock(&hid_lock);

	if (err != 0) {
		printk("Failed to send input report (err %d)\n", err);
		net_buf_unref(buf);
	}
}

/* Turn board button events into mouse input reports. Modeled on the USB HID
 * mouse sample: two buttons plus relative motion driven by four keys. The
 * board's devicetree maps its buttons to INPUT_KEY_0..3 (see the bundled
 * native_sim overlay). The callback only updates the button state and queues
 * the report for the main thread, so it never waits for a TX buffer.
 */
static void input_cb(struct input_event *evt, void *user_data)
{
	struct mouse_msg msg = {0};
	uint8_t *report = msg.report;
	bool pressed = (evt->value != 0);
	bool connected;
	bool known = true;

	ARG_UNUSED(user_data);

	/* This callback sees events from every input device. Event codes overlap
	 * between types (e.g. INPUT_KEY_1 and INPUT_REL_Z are both 2), so only
	 * key events may be mapped to mouse actions.
	 */
	if (evt->type != INPUT_EV_KEY) {
		return;
	}

	/* mouse_buttons is updated even when no report can be sent, so a later
	 * report or GET_REPORT still carries the real state. Relative axes are
	 * one-shot and only set in this report.
	 */
	(void)k_mutex_lock(&hid_lock, K_FOREVER);

	switch (evt->code) {
	case INPUT_KEY_0:
		WRITE_BIT(mouse_buttons, MOUSE_BTN_LEFT, pressed);
		break;
	case INPUT_KEY_1:
		WRITE_BIT(mouse_buttons, MOUSE_BTN_RIGHT, pressed);
		break;
	case INPUT_KEY_2:
		report[MOUSE_X_REPORT_IDX] = pressed ? 10U : 0U;
		break;
	case INPUT_KEY_3:
		report[MOUSE_Y_REPORT_IDX] = pressed ? 10U : 0U;
		break;
	default:
		known = false;
		break;
	}

	report[MOUSE_BTN_REPORT_IDX] = mouse_buttons;
	connected = (default_hid != NULL);
	msg.session = hid_session;

	(void)k_mutex_unlock(&hid_lock);

	if (!known) {
		printk("Unrecognized input code %u value %d\n", evt->code, evt->value);
		return;
	}

	/* Without a host there is nobody to send the report to. The button
	 * state above is still kept for GET_REPORT.
	 */
	if (!connected) {
		return;
	}

	/* Every report carries the current state of the buttons. When the
	 * queue is full, drop the oldest report instead of this one, so that
	 * the last report the host gets always has the current button state.
	 * Dropping this report could lose a button release, and the host would
	 * then see the button as still pressed.
	 */
	while (k_msgq_put(&mouse_msgq, &msg, K_NO_WAIT) != 0) {
		struct mouse_msg oldest;

		if (k_msgq_get(&mouse_msgq, &oldest, K_NO_WAIT) == 0) {
			printk("Oldest input report dropped: queue full\n");
		}
	}
}
INPUT_CALLBACK_DEFINE(NULL, input_cb, NULL);

static void hid_connected_cb(struct bt_hid_device *hid)
{
	printk("HID connected\n");

	(void)k_mutex_lock(&hid_lock, K_FOREVER);
	default_hid = hid;
	hid_session++;
	(void)k_mutex_unlock(&hid_lock);
}

static void hid_disconnected_cb(struct bt_hid_device *hid)
{
	int err;

	ARG_UNUSED(hid);

	printk("HID disconnected\n");

	(void)k_mutex_lock(&hid_lock, K_FOREVER);
	default_hid = NULL;
	/* The next session starts in Report Protocol Mode, as in the stack */
	hid_boot_mode = false;
	(void)k_mutex_unlock(&hid_lock);

	/* The reports queued for this session will not be sent */
	k_msgq_purge(&mouse_msgq);

	if (vcu_unplug_pending) {
		vcu_unplug_pending = false;

		err = bt_br_unpair(&vcu_peer);
		if (err != 0) {
			printk("Failed to remove the bond (err %d)\n", err);
		}
	}
}

static int hid_set_report_cb(struct bt_hid_device *hid, uint8_t type, struct net_buf *buf)
{
	ARG_UNUSED(hid);

	/* The mouse descriptor declares no OUTPUT or FEATURE report, and only a
	 * device that declares one has to support SET_REPORT (HID spec v1.1.2,
	 * 3.1.2.4). Reject the request instead of acknowledging a report that
	 * does not exist. A device with such reports would validate the type
	 * and Report ID against its descriptor and apply the payload.
	 */
	printk("Set Report: type %u len %u (unsupported)\n", type, buf->len);

	/* Mapped to ERR_UNSUPPORTED_REQUEST by the stack */
	return -EOPNOTSUPP;
}

static int hid_get_report_cb(struct bt_hid_device *hid, uint8_t type, bool size_present,
			     struct net_buf *req, struct net_buf *rsp)
{
	uint8_t data[MOUSE_REPORT_COUNT] = {0};
	uint16_t buffer_size = 0U;
	bool report_id_present;
	uint8_t report_id = 0U;
	bool boot_mode;
	uint8_t buttons;
	uint16_t len;

	ARG_UNUSED(hid);

	/* req holds an optional 1-octet Report ID followed, when the Size bit
	 * is set, by a 2-octet BufferSize. That leaves 0 or 1 octet without
	 * the Size bit and 2 or 3 octets with it; an odd length means a
	 * Report ID is present.
	 */
	switch (req->len) {
	case 0:
	case 1:
		if (size_present) {
			return -EINVAL;
		}

		break;
	case 2:
	case 3:
		if (!size_present) {
			return -EINVAL;
		}

		break;
	default:
		return -EINVAL;
	}

	report_id_present = (req->len & 1U) != 0U;
	if (report_id_present) {
		report_id = net_buf_pull_u8(req);
	}

	if (size_present) {
		buffer_size = net_buf_pull_le16(req);
	}

	printk("Get Report: type %u id %u size %u\n", type, report_id, buffer_size);

	/* The mouse descriptor above declares INPUT reports only */
	if (type != BT_HID_REPORT_TYPE_INPUT) {
		/* Mapped to ERR_INVALID_PARAMETER by the stack */
		return -EINVAL;
	}

	(void)k_mutex_lock(&hid_lock, K_FOREVER);
	boot_mode = hid_boot_mode;
	buttons = mouse_buttons;
	(void)k_mutex_unlock(&hid_lock);

	/* In Report Protocol the descriptor declares no Report ID, so the
	 * request shall not carry one. In Boot Protocol the request requires
	 * the Report ID field, and only the mouse boot report exists (HID spec
	 * v1.1.2, 3.1.2.3).
	 */
	if (boot_mode && !report_id_present) {
		return -EINVAL;
	}

	if (report_id_present && (!boot_mode || (report_id != HID_BOOT_MOUSE_REPORT_ID))) {
		/* Mapped to ERR_INVALID_REPORT_ID by the stack */
		return -ENOENT;
	}

	/* Report the current buttons; relative motion has no pending value.
	 * Report Protocol carries buttons + X + Y + wheel with no Report ID;
	 * Boot Protocol carries Report ID 2 followed by buttons + X + Y (HID
	 * spec v1.1.2, 3.3.2 and Table 3.15).
	 */
	BUILD_ASSERT(HID_BOOT_MOUSE_REPORT_LEN <= MOUSE_REPORT_COUNT);

	if (boot_mode) {
		data[0] = HID_BOOT_MOUSE_REPORT_ID;
		data[1] = buttons;
		len = HID_BOOT_MOUSE_REPORT_LEN;
	} else {
		data[MOUSE_BTN_REPORT_IDX] = buttons;
		len = MOUSE_REPORT_COUNT;
	}

	/* When the Size bit is set the response must not exceed BufferSize */
	if (size_present) {
		if (buffer_size == 0U) {
			return -EINVAL;
		}

		len = MIN(len, buffer_size);
	}

	if (len > net_buf_tailroom(rsp)) {
		return -ENOMEM;
	}

	/* The stack prepends the HIDP DATA header and sends the response once
	 * this callback returns 0.
	 */
	(void)net_buf_add_mem(rsp, data, len);

	return 0;
}

static int hid_set_protocol_cb(struct bt_hid_device *hid, uint8_t protocol)
{
	ARG_UNUSED(hid);

	printk("Set Protocol: %s\n", protocol == BT_HID_PROTOCOL_BOOT_MODE ? "Boot" : "Report");

	(void)k_mutex_lock(&hid_lock, K_FOREVER);
	hid_boot_mode = (protocol == BT_HID_PROTOCOL_BOOT_MODE);
	(void)k_mutex_unlock(&hid_lock);

	return 0;
}

static void hid_vc_unplug_cb(struct bt_hid_device *hid)
{
	struct bt_conn *conn = bt_hid_device_get_conn(hid);

	printk("Virtual cable unplug\n");

	/* The bonding information for the peer that requested the unplug has to
	 * be destroyed. Defer it to the disconnected callback: bt_br_unpair()
	 * drops the ACL, so unpairing here would tear down the still-open HID
	 * channels out of order.
	 */
	if (conn != NULL) {
		bt_addr_copy(&vcu_peer, bt_conn_get_dst_br(conn));
		vcu_unplug_pending = true;
		bt_conn_unref(conn);
	}
}

static void hid_suspend_cb(struct bt_hid_device *hid, bool suspended)
{
	ARG_UNUSED(hid);

	printk("HID Host %s\n", suspended ? "suspended" : "exit suspend");
}

static const struct bt_hid_device_cb hid_cb = {
	.connected = hid_connected_cb,
	.disconnected = hid_disconnected_cb,
	.set_report = hid_set_report_cb,
	.get_report = hid_get_report_cb,
	.set_protocol = hid_set_protocol_cb,
	/* A mouse has no output report, so no output_report callback */
	.vc_unplug = hid_vc_unplug_cb,
	.suspend = hid_suspend_cb,
};

static void connected(struct bt_conn *conn, uint8_t err)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		printk("Connection failed (err 0x%02x)\n", err);
		return;
	}

	printk("Connected\n");
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);

	printk("Disconnected (reason 0x%02x)\n", reason);
}

static void security_changed(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	char addr[BT_ADDR_STR_LEN];

	bt_addr_to_str(bt_conn_get_dst_br(conn), addr, sizeof(addr));

	printk("Security changed: %s level %u (err %d)\n", addr, level, err);
}

static struct bt_conn_cb conn_callbacks = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
};

static void bt_ready(int err)
{
	if (err != 0) {
		printk("Bluetooth init failed (err %d)\n", err);
		return;
	}

	if (IS_ENABLED(CONFIG_SETTINGS)) {
		err = settings_load();
		if (err != 0) {
			printk("Settings load failed (err %d)\n", err);
		}
	}

	printk("Bluetooth initialized\n");

	err = bt_conn_cb_register(&conn_callbacks);
	if (err != 0) {
		printk("Failed to register connection callbacks (err %d)\n", err);
		return;
	}

	err = bt_hid_device_register(&hid_cb);
	if (err != 0) {
		printk("HID register failed (err %d)\n", err);
		return;
	}

	err = bt_sdp_register_service(&hid_rec);
	if (err != 0) {
		printk("SDP register failed (err %d)\n", err);
		return;
	}

	err = bt_br_set_connectable(true, NULL);
	if (err != 0) {
		printk("Set connectable failed (err %d)\n", err);
		return;
	}

	err = bt_br_set_discoverable(true, false);
	if (err != 0) {
		printk("Set discoverable failed (err %d)\n", err);
		return;
	}

	printk("HID Mouse Device ready, waiting for connections...\n");
}

int main(void)
{
	int err;

	printk("Bluetooth HID Device Mouse demo\n");

	err = bt_enable(bt_ready);
	if (err != 0) {
		printk("Bluetooth init failed (err %d)\n", err);
		return 0;
	}

	while (true) {
		struct mouse_msg msg;

		(void)k_msgq_get(&mouse_msgq, &msg, K_FOREVER);
		send_mouse_report(&msg);
	}

	return 0;
}
