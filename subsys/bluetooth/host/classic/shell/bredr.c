/** @file
 * @brief Bluetooth BR/EDR shell module
 *
 * Provide some Bluetooth shell commands that can be useful to applications.
 */

/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/types.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/kernel.h>

#include <zephyr/settings/settings.h>

#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/classic/rfcomm.h>
#include <zephyr/bluetooth/classic/sdp.h>
#include <zephyr/bluetooth/classic/classic.h>
#include <zephyr/bluetooth/classic/l2cap_br.h>

#include <zephyr/shell/shell.h>

#include <host/shell/bt.h>
#include <common/bt_shell_private.h>

#if defined(CONFIG_BT_CONN)
/* Connection context for BR/EDR legacy pairing in sec mode 3 */
static struct bt_conn *pairing_conn;
#endif /* CONFIG_BT_CONN */

#define DATA_BREDR_MTU 200

NET_BUF_POOL_FIXED_DEFINE(data_tx_pool, 1, BT_L2CAP_SDU_BUF_SIZE(DATA_BREDR_MTU),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);
NET_BUF_POOL_FIXED_DEFINE(data_rx_pool, 1, DATA_BREDR_MTU, 8, NULL);

#define SDP_CLIENT_USER_BUF_LEN 512
NET_BUF_POOL_FIXED_DEFINE(sdp_client_pool, CONFIG_BT_MAX_CONN, SDP_CLIENT_USER_BUF_LEN, 8, NULL);

static int cmd_auth_pincode(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_conn *conn;
	uint8_t max = 16U;

	if (default_conn) {
		conn = default_conn;
	} else if (pairing_conn) {
		conn = pairing_conn;
	} else {
		conn = NULL;
	}

	if (!conn) {
		shell_print(sh, "Not connected");
		return -ENOEXEC;
	}

	if (strlen(argv[1]) > max) {
		shell_print(sh, "PIN code value invalid - enter max %u digits", max);
		return -ENOEXEC;
	}

	shell_print(sh, "PIN code \"%s\" applied", argv[1]);

	bt_conn_auth_pincode_entry(conn, argv[1]);

	return 0;
}

static int cmd_connect(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_conn *conn;
	bt_addr_t addr;
	int err;

	err = bt_addr_from_str(argv[1], &addr);
	if (err) {
		shell_print(sh, "Invalid peer address (err %d)", err);
		return -ENOEXEC;
	}

	conn = bt_conn_create_br(&addr, BT_BR_CONN_PARAM_DEFAULT);
	if (!conn) {
		shell_print(sh, "Connection failed");
		return -ENOEXEC;
	}

	shell_print(sh, "Connection pending");

	/* unref connection obj in advance as app user */
	bt_conn_unref(conn);

	return 0;
}

static void br_device_found(const bt_addr_t *addr, int8_t rssi, const uint8_t cod[3],
			    const uint8_t eir[240])
{
	char name[239];
	int len = 240;

	(void)memset(name, 0, sizeof(name));

	while (len) {
		if (len < 2) {
			break;
		}

		/* Look for early termination */
		if (!eir[0]) {
			break;
		}

		/* Check if field length is correct */
		if (eir[0] > len - 1) {
			break;
		}

		switch (eir[1]) {
		case BT_DATA_NAME_SHORTENED:
		case BT_DATA_NAME_COMPLETE:
			if (eir[0] > sizeof(name) - 1) {
				memcpy(name, &eir[2], sizeof(name) - 1);
			} else {
				memcpy(name, &eir[2], eir[0] - 1);
			}
			break;
		default:
			break;
		}

		/* Parse next AD Structure */
		len -= eir[0] + 1;
		eir += eir[0] + 1;
	}

	bt_shell_print("[DEVICE]: %s, RSSI %i %s", bt_addr_str(addr), rssi, name);
}

static struct bt_br_discovery_result br_discovery_results[5];

static void br_discovery_complete(const struct bt_br_discovery_result *results, size_t count)
{
	size_t i;

	bt_shell_print("BR/EDR discovery complete");

	for (i = 0; i < count; i++) {
		br_device_found(&results[i].addr, results[i].rssi, results[i].cod, results[i].eir);
	}
}

static struct bt_br_discovery_cb discovery_cb = {
	.recv = NULL,
	.timeout = br_discovery_complete,
};

static int cmd_discovery(const struct shell *sh, size_t argc, char *argv[])
{
	const char *action;

	action = argv[1];
	if (!strcmp(action, "on")) {
		static bool reg_cb = true;
		struct bt_br_discovery_param param;

		param.limited = false;
		param.length = 8U;

		if (argc > 2) {
			param.length = atoi(argv[2]);
		}

		if (argc > 3 && !strcmp(argv[3], "limited")) {
			param.limited = true;
		}

		if (reg_cb) {
			reg_cb = false;
			bt_br_discovery_cb_register(&discovery_cb);
		}

		if (bt_br_discovery_start(&param, br_discovery_results,
					  ARRAY_SIZE(br_discovery_results)) < 0) {
			shell_print(sh, "Failed to start discovery");
			return -ENOEXEC;
		}

		shell_print(sh, "Discovery started");
	} else if (!strcmp(action, "off")) {
		if (bt_br_discovery_stop()) {
			shell_print(sh, "Failed to stop discovery");
			return -ENOEXEC;
		}

		shell_print(sh, "Discovery stopped");
	} else {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	return 0;
}

struct bt_l2cap_br_server {
	struct bt_l2cap_server server;
#if defined(CONFIG_BT_L2CAP_RET_FC)
	uint8_t options;
#endif /* CONFIG_BT_L2CAP_RET_FC */
};

struct l2cap_br_chan {
	struct bt_l2cap_br_chan chan;
#if defined(CONFIG_BT_L2CAP_RET_FC)
	struct k_fifo l2cap_recv_fifo;
	bool hold_credit;
#endif /* CONFIG_BT_L2CAP_RET_FC */
};

static int l2cap_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	struct l2cap_br_chan *br_chan = CONTAINER_OF(chan, struct l2cap_br_chan, chan.chan);

	bt_shell_print("Incoming data channel %p len %u", chan, buf->len);

	if (buf->len) {
		bt_shell_hexdump(buf->data, buf->len);
	}

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (br_chan->hold_credit) {
		k_fifo_put(&br_chan->l2cap_recv_fifo, buf);
		return -EINPROGRESS;
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */
	(void)br_chan;

	return 0;
}

static void l2cap_connected(struct bt_l2cap_chan *chan)
{
	struct l2cap_br_chan *br_chan = CONTAINER_OF(chan, struct l2cap_br_chan, chan.chan);

	bt_shell_print("Channel %p connected", chan);

#if defined(CONFIG_BT_L2CAP_RET_FC)
	switch (br_chan->chan.rx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		bt_shell_print("It is basic mode");
		if (br_chan->hold_credit) {
			br_chan->hold_credit = false;
			bt_shell_warn("hold_credit is unsupported in basic mode");
		}
		break;
	case BT_L2CAP_BR_LINK_MODE_RET:
		bt_shell_print("It is retransmission mode");
		break;
	case BT_L2CAP_BR_LINK_MODE_FC:
		bt_shell_print("It is flow control mode");
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		bt_shell_print("It is enhance retransmission mode");
		break;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		bt_shell_print("It is streaming mode");
		break;
	default:
		bt_shell_error("It is unknown mode");
		break;
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */
	(void)br_chan;
}

static void l2cap_disconnected(struct bt_l2cap_chan *chan)
{
#if defined(CONFIG_BT_L2CAP_RET_FC)
	struct l2cap_br_chan *br_chan = CONTAINER_OF(chan, struct l2cap_br_chan, chan.chan);
#endif /* CONFIG_BT_L2CAP_RET_FC */

	bt_shell_print("Channel %p disconnected", chan);

#if defined(CONFIG_BT_L2CAP_RET_FC)
	net_buf_fifo_purge(&br_chan->l2cap_recv_fifo);
#endif /* CONFIG_BT_L2CAP_RET_FC */
}

static struct net_buf *l2cap_alloc_buf(struct bt_l2cap_chan *chan)
{
	bt_shell_print("Channel %p requires buffer", chan);

	return net_buf_alloc(&data_rx_pool, K_NO_WAIT);
}

#if defined(CONFIG_BT_L2CAP_SEG_RECV)
static void seg_recv(struct bt_l2cap_chan *chan, size_t sdu_len, off_t seg_offset,
		     struct net_buf_simple *seg)
{
	bt_shell_print("Incoming data channel %p SDU len %u offset %lu len %u", chan, sdu_len,
		       seg_offset, seg->len);

	if (seg->len) {
		bt_shell_hexdump(seg->data, seg->len);
	}
}
#endif /* CONFIG_BT_L2CAP_SEG_RECV */

static const struct bt_l2cap_chan_ops l2cap_ops = {
	.alloc_buf = l2cap_alloc_buf,
	.recv = l2cap_recv,
	.connected = l2cap_connected,
	.disconnected = l2cap_disconnected,
#if defined(CONFIG_BT_L2CAP_SEG_RECV)
	.seg_recv = seg_recv,
#endif /* CONFIG_BT_L2CAP_SEG_RECV */
};

#define BT_L2CAP_BR_SERVER_OPT_RET           BIT(0)
#define BT_L2CAP_BR_SERVER_OPT_FC            BIT(1)
#define BT_L2CAP_BR_SERVER_OPT_ERET          BIT(2)
#define BT_L2CAP_BR_SERVER_OPT_STREAM        BIT(3)
#define BT_L2CAP_BR_SERVER_OPT_MODE_OPTIONAL BIT(4)
#define BT_L2CAP_BR_SERVER_OPT_EXT_WIN_SIZE  BIT(5)
#define BT_L2CAP_BR_SERVER_OPT_HOLD_CREDIT   BIT(6)

static struct l2cap_br_chan l2cap_chan = {
	.chan = {
		.chan.ops = &l2cap_ops,
		/* Set for now min. MTU */
		.rx.mtu = DATA_BREDR_MTU,
	},
#if defined(CONFIG_BT_L2CAP_RET_FC)
	.l2cap_recv_fifo = Z_FIFO_INITIALIZER(l2cap_chan.l2cap_recv_fifo),
#endif /* CONFIG_BT_L2CAP_RET_FC */
};

static int l2cap_accept(struct bt_conn *conn, struct bt_l2cap_server *server,
			struct bt_l2cap_chan **chan)
{
	struct bt_l2cap_br_server *br_server;

	br_server = CONTAINER_OF(server, struct bt_l2cap_br_server, server);

	bt_shell_print("Incoming BR/EDR conn %p", conn);

	if (l2cap_chan.chan.chan.conn) {
		bt_shell_error("No channels available");
		return -ENOMEM;
	}

	*chan = &l2cap_chan.chan.chan;

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (br_server->options & BT_L2CAP_BR_SERVER_OPT_HOLD_CREDIT) {
		l2cap_chan.hold_credit = true;
	} else {
		l2cap_chan.hold_credit = false;
	}

	if (br_server->options & BT_L2CAP_BR_SERVER_OPT_EXT_WIN_SIZE) {
		l2cap_chan.chan.rx.extended_control = true;
	} else {
		l2cap_chan.chan.rx.extended_control = false;
	}

	if (br_server->options & BT_L2CAP_BR_SERVER_OPT_MODE_OPTIONAL) {
		l2cap_chan.chan.rx.optional = true;
	} else {
		l2cap_chan.chan.rx.optional = false;
	}

	l2cap_chan.chan.rx.fcs = BT_L2CAP_BR_FCS_16BIT;

	if (br_server->options & BT_L2CAP_BR_SERVER_OPT_STREAM) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_STREAM;
		l2cap_chan.chan.rx.max_window = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
		l2cap_chan.chan.rx.max_transmit = 0;
	} else if (br_server->options & BT_L2CAP_BR_SERVER_OPT_ERET) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_ERET;
		l2cap_chan.chan.rx.max_window = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
		l2cap_chan.chan.rx.max_transmit = 3;
	} else if (br_server->options & BT_L2CAP_BR_SERVER_OPT_FC) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_FC;
		l2cap_chan.chan.rx.max_window = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
		l2cap_chan.chan.rx.max_transmit = 3;
	} else if (br_server->options & BT_L2CAP_BR_SERVER_OPT_RET) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_RET;
		l2cap_chan.chan.rx.max_window = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
		l2cap_chan.chan.rx.max_transmit = 3;
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */
	(void)br_server;
	return 0;
}

static struct bt_l2cap_br_server l2cap_server = {
	.server = {
		.accept = l2cap_accept,
	},
};

static int cmd_l2cap_register(const struct shell *sh, size_t argc, char *argv[])
{
	if (l2cap_server.server.psm) {
		shell_print(sh, "Already registered");
		return -ENOEXEC;
	}

	l2cap_server.server.psm = strtoul(argv[1], NULL, 16);

#if defined(CONFIG_BT_L2CAP_RET_FC)
	l2cap_server.options = 0;

	if (!strcmp(argv[2], "none")) {
		/* Support mode: None */
	} else if (!strcmp(argv[2], "ret")) {
		l2cap_server.options |= BT_L2CAP_BR_SERVER_OPT_RET;
	} else if (!strcmp(argv[2], "fc")) {
		l2cap_server.options |= BT_L2CAP_BR_SERVER_OPT_FC;
	} else if (!strcmp(argv[2], "eret")) {
		l2cap_server.options |= BT_L2CAP_BR_SERVER_OPT_ERET;
	} else if (!strcmp(argv[2], "stream")) {
		l2cap_server.options |= BT_L2CAP_BR_SERVER_OPT_STREAM;
	} else {
		l2cap_server.server.psm = 0;
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	for (size_t index = 3; index < argc; index++) {
		if (!strcmp(argv[index], "hold_credit")) {
			l2cap_server.options |= BT_L2CAP_BR_SERVER_OPT_HOLD_CREDIT;
		} else if (!strcmp(argv[index], "mode_optional")) {
			l2cap_server.options |= BT_L2CAP_BR_SERVER_OPT_MODE_OPTIONAL;
		} else if (!strcmp(argv[index], "extended_control")) {
			l2cap_server.options |= BT_L2CAP_BR_SERVER_OPT_EXT_WIN_SIZE;
		} else {
			l2cap_server.server.psm = 0;
			shell_help(sh);
			return SHELL_CMD_HELP_PRINTED;
		}
	}

	if ((l2cap_server.options & BT_L2CAP_BR_SERVER_OPT_EXT_WIN_SIZE) &&
	    (!(l2cap_server.options &
	       (BT_L2CAP_BR_SERVER_OPT_ERET | BT_L2CAP_BR_SERVER_OPT_STREAM)))) {
		shell_error(sh, "[extended_control] only supports mode eret and stream");
		l2cap_server.server.psm = 0U;
		return -ENOEXEC;
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */

	if (bt_l2cap_br_server_register(&l2cap_server.server) < 0) {
		shell_error(sh, "Unable to register psm");
		l2cap_server.server.psm = 0U;
		return -ENOEXEC;
	}

	shell_print(sh, "L2CAP psm %04x registered", l2cap_server.server.psm);

	return 0;
}

#if defined(CONFIG_BT_ATT_BR)
static void att_br_connected(struct bt_conn *conn, int err)
{
	if (err != 0) {
		bt_shell_error("ATT bearer failed to connect (err %d)", err);
		return;
	}

	bt_shell_print("ATT bearer connected");
}

static void att_br_disconnected(struct bt_conn *conn)
{
	bt_shell_print("ATT bearer disconnected");
}

static struct bt_att_br_cb att_br_cb = {
	.connected = att_br_connected,
	.disconnected = att_br_disconnected,
};

/* Registered by the first ATT command, as discovery_cb is. A bearer that
 * the peer connects before is not reported.
 */
static void att_br_cb_init(void)
{
	static bool registered;

	if (!registered) {
		(void)bt_att_br_cb_register(&att_br_cb);
		registered = true;
	}
}

static int cmd_att_connect(const struct shell *sh, size_t argc, char *argv[])
{
	int err;

	if (default_conn == NULL) {
		shell_error(sh, "Not connected");
		return -ENOEXEC;
	}

	att_br_cb_init();

	err = bt_att_br_connect(default_conn);
	if (err != 0) {
		shell_error(sh, "ATT connect failed (err %d)", err);
		return -ENOEXEC;
	}

	shell_print(sh, "ATT connection pending");

	return 0;
}

static int cmd_att_disconnect(const struct shell *sh, size_t argc, char *argv[])
{
	int err;

	if (default_conn == NULL) {
		shell_error(sh, "Not connected");
		return -ENOEXEC;
	}

	att_br_cb_init();

	err = bt_att_br_disconnect(default_conn);
	if (err != 0) {
		shell_error(sh, "ATT disconnect failed (err %d)", err);
		return -ENOEXEC;
	}

	return 0;
}
#endif /* CONFIG_BT_ATT_BR */

static int cmd_l2cap_connect(const struct shell *sh, size_t argc, char *argv[])
{
	uint16_t psm;
	struct bt_conn_info info;
	int err;

	if (!default_conn) {
		shell_error(sh, "Not connected");
		return -ENOEXEC;
	}

	if (l2cap_chan.chan.chan.conn) {
		bt_shell_error("No channels available");
		return -ENOMEM;
	}

	err = bt_conn_get_info(default_conn, &info);
	if ((err < 0) || (info.type != BT_CONN_TYPE_BR)) {
		shell_error(sh, "Invalid conn type");
		return -ENOEXEC;
	}

	psm = strtoul(argv[1], NULL, 16);

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (!strcmp(argv[2], "none")) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_BASIC;
	} else if (!strcmp(argv[2], "ret")) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_RET;
		l2cap_chan.chan.rx.max_transmit = 3;
	} else if (!strcmp(argv[2], "fc")) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_FC;
		l2cap_chan.chan.rx.max_transmit = 3;
	} else if (!strcmp(argv[2], "eret")) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_ERET;
		l2cap_chan.chan.rx.max_transmit = 3;
	} else if (!strcmp(argv[2], "stream")) {
		l2cap_chan.chan.rx.mode = BT_L2CAP_BR_LINK_MODE_STREAM;
		l2cap_chan.chan.rx.max_transmit = 0;
	} else {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	l2cap_chan.hold_credit = false;
	l2cap_chan.chan.rx.optional = false;
	l2cap_chan.chan.rx.extended_control = false;

	for (size_t index = 3; index < argc; index++) {
		if (!strcmp(argv[index], "hold_credit")) {
			l2cap_chan.hold_credit = true;
		} else if (!strcmp(argv[index], "mode_optional")) {
			l2cap_chan.chan.rx.optional = true;
		} else if (!strcmp(argv[index], "extended_control")) {
			l2cap_chan.chan.rx.extended_control = true;
		} else {
			shell_help(sh);
			return SHELL_CMD_HELP_PRINTED;
		}
	}

	if ((l2cap_chan.chan.rx.extended_control) &&
	    ((l2cap_chan.chan.rx.mode != BT_L2CAP_BR_LINK_MODE_ERET) &&
	     (l2cap_chan.chan.rx.mode != BT_L2CAP_BR_LINK_MODE_STREAM))) {
		shell_error(sh, "[extended_control] only supports mode eret and stream");
		return -ENOEXEC;
	}

	if (l2cap_chan.hold_credit && (l2cap_chan.chan.rx.mode == BT_L2CAP_BR_LINK_MODE_BASIC)) {
		shell_error(sh, "[hold_credit] cannot support basic mode");
		return -ENOEXEC;
	}

	l2cap_chan.chan.rx.max_window = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
#endif /* CONFIG_BT_L2CAP_RET_FC */

	err = bt_l2cap_chan_connect(default_conn, &l2cap_chan.chan.chan, psm);
	if (err < 0) {
		shell_error(sh, "Unable to connect to psm %u (err %d)", psm, err);
	} else {
		shell_print(sh, "L2CAP connection pending");
	}

	return err;
}

static int cmd_l2cap_disconnect(const struct shell *sh, size_t argc, char *argv[])
{
	int err;

	err = bt_l2cap_chan_disconnect(&l2cap_chan.chan.chan);
	if (err) {
		shell_error(sh, "Unable to disconnect: %d", err);
	}

	return err;
}

static int cmd_l2cap_send(const struct shell *sh, size_t argc, char *argv[])
{
	static uint8_t buf_data[DATA_BREDR_MTU];
	int err, len = DATA_BREDR_MTU, count = 1;
	struct net_buf *buf;

	if (argc > 1) {
		count = strtoul(argv[1], NULL, 10);
	}

	if (argc > 2) {
		len = strtoul(argv[2], NULL, 10);
		if (len > DATA_BREDR_MTU) {
			shell_error(sh, "Length exceeds TX MTU for the channel");
			return -ENOEXEC;
		}
	}

	len = MIN(l2cap_chan.chan.tx.mtu, len);

	while (count--) {
		shell_print(sh, "Rem %d", count);
		buf = net_buf_alloc(&data_tx_pool, K_SECONDS(2));
		if (!buf) {
			if (l2cap_chan.chan.state != BT_L2CAP_CONNECTED) {
				shell_error(sh, "Channel disconnected, stopping TX");

				return -EAGAIN;
			}
			shell_error(sh, "Allocation timeout, stopping TX");

			return -EAGAIN;
		}
		net_buf_reserve(buf, BT_L2CAP_CHAN_SEND_RESERVE);
		memset(buf_data, count, sizeof(buf_data));

		net_buf_add_mem(buf, buf_data, len);
		err = bt_l2cap_chan_send(&l2cap_chan.chan.chan, buf);
		if (err < 0) {
			shell_error(sh, "Unable to send: %d", err);
			net_buf_unref(buf);
			return -ENOEXEC;
		}
	}

	return 0;
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static int cmd_l2cap_credits(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	struct net_buf *buf;

	buf = k_fifo_get(&l2cap_chan.l2cap_recv_fifo, K_NO_WAIT);
	if (buf != NULL) {
		err = bt_l2cap_chan_recv_complete(&l2cap_chan.chan.chan, buf);
		if (err < 0) {
			shell_error(sh, "Unable to set recv_complete: %d", err);
		}
	} else {
		shell_warn(sh, "No pending recv buffer");
	}

	return 0;
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

#if defined(CONFIG_BT_TESTING)
static void l2cap_br_echo_req(struct bt_conn *conn, uint8_t identifier, struct net_buf *buf)
{
	bt_shell_print("Incoming ECHO REQ data identifier %u len %u", identifier, buf->len);

	if (buf->len > 0) {
		bt_shell_hexdump(buf->data, buf->len);
	}
}

static void l2cap_br_echo_rsp(struct bt_conn *conn, struct net_buf *buf)
{
	bt_shell_print("Incoming ECHO RSP data len %u", buf->len);

	if (buf->len > 0) {
		bt_shell_hexdump(buf->data, buf->len);
	}
}

static struct bt_l2cap_br_echo_cb echo_cb = {
	.req = l2cap_br_echo_req,
	.rsp = l2cap_br_echo_rsp,
};

static int cmd_l2cap_echo_reg(const struct shell *sh, size_t argc, char *argv[])
{
	int err;

	err = bt_l2cap_br_echo_cb_register(&echo_cb);
	if (err) {
		shell_error(sh, "Failed to register echo callback: %d", err);
		return err;
	}

	return 0;
}

static int cmd_l2cap_echo_unreg(const struct shell *sh, size_t argc, char *argv[])
{
	int err;

	err = bt_l2cap_br_echo_cb_unregister(&echo_cb);
	if (err) {
		shell_error(sh, "Failed to unregister echo callback: %d", err);
		return err;
	}

	return 0;
}

static int cmd_l2cap_echo_req(const struct shell *sh, size_t argc, char *argv[])
{
	static uint8_t buf_data[DATA_BREDR_MTU];
	int err, len = DATA_BREDR_MTU;
	struct net_buf *buf;

	len = strtoul(argv[1], NULL, 10);
	if (len > DATA_BREDR_MTU) {
		shell_error(sh, "Length exceeds TX MTU for the channel");
		return -ENOEXEC;
	}

	buf = net_buf_alloc(&data_tx_pool, K_SECONDS(2));
	if (!buf) {
		shell_error(sh, "Allocation timeout, stopping TX");
		return -EAGAIN;
	}
	net_buf_reserve(buf, BT_L2CAP_BR_ECHO_REQ_RESERVE);
	for (int i = 0; i < len; i++) {
		buf_data[i] = (uint8_t)i;
	}

	net_buf_add_mem(buf, buf_data, len);
	err = bt_l2cap_br_echo_req(default_conn, buf);
	if (err < 0) {
		shell_error(sh, "Unable to send ECHO REQ: %d", err);
		net_buf_unref(buf);
		return -ENOEXEC;
	}

	return 0;
}

static int cmd_l2cap_echo_rsp(const struct shell *sh, size_t argc, char *argv[])
{
	static uint8_t buf_data[DATA_BREDR_MTU];
	int err, len = DATA_BREDR_MTU;
	uint8_t identifier;
	struct net_buf *buf;

	identifier = (uint8_t)strtoul(argv[1], NULL, 10);

	len = strtoul(argv[2], NULL, 10);
	if (len > DATA_BREDR_MTU) {
		shell_error(sh, "Length exceeds TX MTU for the channel");
		return -ENOEXEC;
	}

	buf = net_buf_alloc(&data_tx_pool, K_SECONDS(2));
	if (!buf) {
		shell_error(sh, "Allocation timeout, stopping TX");
		return -EAGAIN;
	}
	net_buf_reserve(buf, BT_L2CAP_BR_ECHO_RSP_RESERVE);
	for (int i = 0; i < len; i++) {
		buf_data[i] = (uint8_t)i;
	}

	net_buf_add_mem(buf, buf_data, len);
	err = bt_l2cap_br_echo_rsp(default_conn, identifier, buf);
	if (err < 0) {
		shell_error(sh, "Unable to send ECHO RSP: %d", err);
		net_buf_unref(buf);
		return -ENOEXEC;
	}

	return 0;
}
#endif /* CONFIG_BT_TESTING */

static int cmd_discoverable(const struct shell *sh, size_t argc, char *argv[])
{
	int err = 0;
	bool enable;
	bool limited = false;

	enable = shell_strtobool(argv[1], 10, &err);
	if (err) {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	if (argc > 2 && !strcmp(argv[2], "limited")) {
		limited = true;
	}

	err = bt_br_set_discoverable(enable, limited);
	if (err) {
		shell_print(sh, "BR/EDR set/reset discoverable failed (err %d)", err);
		return -ENOEXEC;
	}

	shell_print(sh, "BR/EDR set/reset discoverable done");

	return 0;
}

static bool central_role_required;
static bool auto_reject_conn_req;

static enum bt_br_conn_req_rsp br_conn_req_cb(const bt_addr_t *addr, uint32_t cod)
{
	if (auto_reject_conn_req) {
		return BT_BR_CONN_REQ_REJECT_ADDR;
	}

	if (central_role_required) {
		return BT_BR_CONN_REQ_ACCEPT_CENTRAL;
	}

	return BT_BR_CONN_REQ_ACCEPT_PERIPHERAL;
}

static int cmd_iscan_param(const struct shell *sh, size_t argc, char *argv[])
{
	int err = 0;

	if (argc == 1) {
		err = bt_br_inquiry_scan_update_param(BT_BR_INQUIRY_SCAN_PARAM_DEFAULT);
		if (err != 0) {
			shell_error(sh, "BR/EDR set inquiry scan param (default) failed (err %d)",
				    err);
			return -ENOEXEC;
		}

		shell_print(sh,
			    "BR/EDR update inquiry scan param(interval:0x%04x, window:0x%04x, "
			    "type:%u) success",
			    BT_BR_INQUIRY_SCAN_PARAM_DEFAULT->interval,
			    BT_BR_INQUIRY_SCAN_PARAM_DEFAULT->window,
			    BT_BR_INQUIRY_SCAN_PARAM_DEFAULT->type);
		return 0;
	}

	if (argc == 4) {
		struct bt_br_inquiry_scan_param param;

		param.interval = strtoul(argv[1], NULL, 16);
		param.window = strtoul(argv[2], NULL, 16);
		param.type = strtoul(argv[3], NULL, 16);

		err = bt_br_inquiry_scan_update_param(&param);
		if (err != 0) {
			shell_error(sh,
				    "BR/EDR set inquiry scan param failed "
				    "(interval 0x%04x, window 0x%04x, type %u, err %d)",
				    param.interval, param.window, param.type, err);
			return -ENOEXEC;
		}

		shell_print(sh,
			    "BR/EDR update inquiry scan param(interval:0x%04x, window:0x%04x, "
			    "type:%u) success",
			    param.interval, param.window, param.type);
		return 0;
	}

	shell_help(sh);
	return SHELL_CMD_HELP_PRINTED;
}

static int cmd_connectable(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	const char *action;
	const char *role;
	bt_br_conn_req_func_t func = NULL;

	action = argv[1];

	if (argc > 2) {
		func = br_conn_req_cb;
		role = argv[2];

		if (strcmp(role, "central") == 0) {
			central_role_required = true;
		} else if (strcmp(role, "peripheral") == 0) {
			central_role_required = false;
		} else {
			shell_help(sh);
			return SHELL_CMD_HELP_PRINTED;
		}
	}

	if (!strcmp(action, "on")) {
		err = bt_br_set_connectable(true, func);
	} else if (!strcmp(action, "off")) {
		err = bt_br_set_connectable(false, NULL);
	} else {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	if (err) {
		shell_print(sh, "BR/EDR set/rest connectable failed (err %d)", err);
		return -ENOEXEC;
	}

	shell_print(sh, "BR/EDR set/reset connectable done");

	return 0;
}

static int cmd_auto_reject_conn(const struct shell *sh, size_t argc, char *argv[])
{
	int err = 0;
	bool enable;

	enable = shell_strtobool(argv[1], 0, &err);
	if (err != 0) {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	auto_reject_conn_req = enable;
	shell_print(sh, "Auto reject connection request %s", auto_reject_conn_req ? "yes" : "no");
	shell_print(sh, "This setting only takes effect if the 'connectable' command has the "
		    "optional parameter 'central/peripheral' set.");

	return 0;
}

static int cmd_pscan_mode(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	const struct bt_br_page_scan_param *param;

	if (!strcmp(argv[1], "r0")) {
		param = BT_BR_PAGE_SCAN_PARAM_R0;
	} else if (!strcmp(argv[1], "fr1")) {
		param = BT_BR_PAGE_SCAN_PARAM_FAST_R1;
	} else if (!strcmp(argv[1], "fr2")) {
		param = BT_BR_PAGE_SCAN_PARAM_FAST_R2;
	} else if (!strcmp(argv[1], "mr1")) {
		param = BT_BR_PAGE_SCAN_PARAM_MEDIUM_R1;
	} else if (!strcmp(argv[1], "sr1")) {
		param = BT_BR_PAGE_SCAN_PARAM_SLOW_R1;
	} else if (!strcmp(argv[1], "sr2")) {
		param = BT_BR_PAGE_SCAN_PARAM_SLOW_R2;
	} else {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	err = bt_br_page_scan_update_param(param);
	if (err != 0) {
		shell_error(sh, "BR/EDR update page scan mode failed (err %d)", err);
		return -ENOEXEC;
	}

	shell_print(sh, "BR/EDR update page scan mode success");
	return 0;
}

static int cmd_pscan_param(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	struct bt_br_page_scan_param param;

	param.interval = strtoul(argv[1], NULL, 16);
	param.window = strtoul(argv[2], NULL, 16);
	param.type = strtoul(argv[3], NULL, 16);

	err = bt_br_page_scan_update_param(&param);
	if (err != 0) {
		shell_error(sh, "BR/EDR update page scan param failed (err %d)", err);
		return -ENOEXEC;
	}

	shell_print(
		sh,
		"BR/EDR update page scan param(interval 0x%04x, window 0x%04x, type: %u) success",
		param.interval, param.window, param.type);

	return 0;
}

static int cmd_oob(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_br_oob oob;
	int err;

	err = bt_br_oob_get_local(&oob);
	if (err) {
		shell_print(sh, "BR/EDR OOB data failed");
		return -ENOEXEC;
	}

	shell_print(sh, "BR/EDR OOB data:");
	shell_print(sh, "  bt_addr_str(&oob.addr) %s", bt_addr_str(&oob.addr));
	return 0;
}

static void sdp_attr_value_print_uint(struct bt_sdp_attr_value *value)
{
	switch (value->uint.size) {
	case sizeof(uint8_t):
		bt_shell_print("\tATTR value (8-bit): %x", value->uint.u8);
		break;
	case sizeof(uint16_t):
		bt_shell_print("\tATTR value (16-bit): %x", value->uint.u16);
		break;
	case sizeof(uint32_t):
		bt_shell_print("\tATTR value (32-bit): %x", value->uint.u32);
		break;
	case sizeof(uint64_t):
		bt_shell_print("\tATTR value (64-bit): %llx", value->uint.u64);
		break;
	case sizeof(value->uint.u128):
		bt_shell_print("\tATTR value (128-bit):");
		bt_shell_hexdump(value->uint.u128, sizeof(value->uint.u128));
		break;
	default:
		bt_shell_error("\tInvalid size");
		break;
	}
}

static void sdp_attr_value_print_sint(struct bt_sdp_attr_value *value)
{
	switch (value->sint.size) {
	case sizeof(int8_t):
		bt_shell_print("\tATTR value (8-bit): %x", value->sint.s8);
		break;
	case sizeof(int16_t):
		bt_shell_print("\tATTR value (16-bit): %x", value->sint.s16);
		break;
	case sizeof(int32_t):
		bt_shell_print("\tATTR value (32-bit): %x", value->sint.s32);
		break;
	case sizeof(int64_t):
		bt_shell_print("\tATTR value (64-bit): %llx", value->sint.s64);
		break;
	case sizeof(value->sint.s128):
		bt_shell_print("\tATTR value (128-bit):");
		bt_shell_hexdump(value->sint.s128, sizeof(value->sint.s128));
		break;
	default:
		bt_shell_error("\tInvalid size");
		break;
	}
}

static void sdp_attr_value_print(struct bt_sdp_attr_value *value)
{
	switch (value->type) {
	case BT_SDP_ATTR_VALUE_TYPE_NONE:
		bt_shell_print("\tATTR has not value");
		break;
	case BT_SDP_ATTR_VALUE_TYPE_UINT:
		sdp_attr_value_print_uint(value);
		break;
	case BT_SDP_ATTR_VALUE_TYPE_SINT:
		sdp_attr_value_print_sint(value);
		break;
	case BT_SDP_ATTR_VALUE_TYPE_BOOL:
		bt_shell_print("\tATTR value (bool): %s", value->value ? "true" : "false");
		break;
	case BT_SDP_ATTR_VALUE_TYPE_TEXT:
		bt_shell_print("\tATTR value (TEXT):");
		bt_shell_hexdump(value->text.text, value->text.len);
		break;
	case BT_SDP_ATTR_VALUE_TYPE_URL:
		bt_shell_hexdump(value->url.url, value->url.len);
		break;
	default:
		bt_shell_error("\tUnknown type %u", value->type);
		break;
	}
}

static bool sdp_attr_parse_cb(const struct bt_sdp_attr_value_pair *value, void *user_data)
{
	char str[BT_UUID_STR_LEN];

	if (value == NULL) {
		return true;
	}

	if (value->uuid != NULL) {
		bt_uuid_to_str(value->uuid, str, sizeof(str));
		bt_shell_print("\tATTR UUID %s found", str);
	}

	if (value->value != NULL) {
		sdp_attr_value_print(value->value);
	}

	return true;
}

static bool sdp_record_parse_cb(const struct bt_sdp_attribute *attr, void *user_data)
{
	struct bt_sdp_attr_value value;
	int err;

	if (bt_sdp_attr_has_uuid(attr, BT_UUID_DECLARE_16(BT_SDP_PROTO_L2CAP))) {
		err = bt_sdp_attr_read(attr, BT_UUID_DECLARE_16(BT_SDP_PROTO_L2CAP), &value);
		if (err == 0) {
			bt_shell_print("ATTR UUID %04x read:", BT_SDP_PROTO_L2CAP);
			sdp_attr_value_print(&value);
		}
	}

	bt_shell_print("ATTR ID %04x:", attr->id);

	err = bt_sdp_attr_value_parse(attr, sdp_attr_parse_cb, NULL);
	if (err != 0) {
		bt_shell_error("Failed to parse SDP attribute: %d", err);
	}

	return true;
}

static uint8_t sdp_discover_general(struct bt_conn *conn, struct bt_sdp_client_result *result,
				    const struct bt_sdp_discover_params *params)
{
	int err;
	struct bt_sdp_attribute attr;
	struct bt_sdp_attr_value value;

	if ((result == NULL) || (result->resp_buf == NULL)) {
		return BT_SDP_DISCOVER_UUID_CONTINUE;
	}

	if (bt_sdp_has_attr(result->resp_buf, BT_SDP_ATTR_PROTO_DESC_LIST)) {
		bt_shell_print("ATTR ID %04x found", BT_SDP_ATTR_PROTO_DESC_LIST);

		err = bt_sdp_get_attr(result->resp_buf, BT_SDP_ATTR_PROTO_DESC_LIST, &attr);
		if (err < 0) {
			bt_shell_error("\tFailed to get ATTR");
			goto get_addl_proto;
		}

		bt_shell_print("ATTR UUID %04x read:", BT_SDP_PROTO_L2CAP);

		err = bt_sdp_attr_read(&attr, BT_UUID_DECLARE_16(BT_SDP_PROTO_L2CAP), &value);
		if (err < 0) {
			bt_shell_print("\tNo ATTR Value");
			goto get_addl_proto;
		}

		sdp_attr_value_print(&value);
	} else {
		bt_shell_print("ATTR ID %04x not found", BT_SDP_ATTR_PROTO_DESC_LIST);
	}

get_addl_proto:
	if (bt_sdp_has_attr(result->resp_buf, BT_SDP_ATTR_ADD_PROTO_DESC_LIST)) {
		ssize_t count;

		bt_shell_print("ATTR ID %04x found", BT_SDP_ATTR_ADD_PROTO_DESC_LIST);

		err = bt_sdp_get_attr(result->resp_buf, BT_SDP_ATTR_ADD_PROTO_DESC_LIST, &attr);
		if (err < 0) {
			bt_shell_error("\tFailed to get ATTR");
			goto parse_record;
		}

		count = bt_sdp_attr_addl_proto_count(&attr);
		if (count < 0) {
			bt_shell_print("\tNo protocol descriptors found");
			goto parse_record;
		} else {
			bt_shell_print("\tProtocol descriptors count %d", count);
		}

		for (uint16_t index = 0; index < count; index++) {
			bt_shell_print("ATTR UUID %04x[%d] read:", BT_SDP_PROTO_L2CAP, index);
			err = bt_sdp_attr_addl_proto_read(&attr, index,
							  BT_UUID_DECLARE_16(BT_SDP_PROTO_L2CAP),
							  &value);
			if (err < 0) {
				bt_shell_print("\tNo ATTR Value");
				goto parse_record;
			}

			sdp_attr_value_print(&value);
		}
	} else {
		bt_shell_print("ATTR ID %04x not found", BT_SDP_ATTR_ADD_PROTO_DESC_LIST);
	}

parse_record:
	err = bt_sdp_record_parse(result->resp_buf, sdp_record_parse_cb, NULL);
	if (err != 0) {
		bt_shell_error("Failed to parse record %d", err);
	}

	return BT_SDP_DISCOVER_UUID_CONTINUE;
}

static uint8_t sdp_hfp_ag_user(struct bt_conn *conn, struct bt_sdp_client_result *result,
			       const struct bt_sdp_discover_params *params)
{
	uint16_t param, version;
	uint16_t features;
	int err;

	if (result && result->resp_buf) {
		bt_shell_print("SDP HFPAG data@%p (len %u) hint %u from remote %s",
			       result->resp_buf, result->resp_buf->len, result->next_record_hint,
			       bt_conn_dst_str(conn));

		/*
		 * Focus to get BT_SDP_ATTR_PROTO_DESC_LIST attribute item to
		 * get HFPAG Server Channel Number operating on RFCOMM protocol.
		 */
		err = bt_sdp_get_proto_param(result->resp_buf, BT_SDP_PROTO_RFCOMM, &param);
		if (err < 0) {
			bt_shell_error("Error getting Server CN, err %d", err);
			goto done;
		}
		bt_shell_print("HFPAG Server CN param 0x%04x", param);

		err = bt_sdp_get_profile_version(result->resp_buf, BT_SDP_HANDSFREE_SVCLASS,
						 &version);
		if (err < 0) {
			bt_shell_error("Error getting profile version, err %d", err);
			goto done;
		}
		bt_shell_print("HFP version param 0x%04x", version);

		/*
		 * Focus to get BT_SDP_ATTR_SUPPORTED_FEATURES attribute item to
		 * get profile Supported Features mask.
		 */
		err = bt_sdp_get_features(result->resp_buf, &features);
		if (err < 0) {
			bt_shell_error("Error getting HFPAG Features, err %d", err);
			goto done;
		}
		bt_shell_print("HFPAG Supported Features param 0x%04x", features);
	} else {
		bt_shell_print("No SDP HFPAG data from remote %s", bt_conn_dst_str(conn));
	}
done:
	return BT_SDP_DISCOVER_UUID_CONTINUE;
}

static uint8_t sdp_hfp_hf_user(struct bt_conn *conn,
			       struct bt_sdp_client_result *result,
			       const struct bt_sdp_discover_params *params)
{
	uint16_t param, version;
	uint16_t features;
	int err;

	if (result && result->resp_buf) {
		bt_shell_print("SDP HFPHF data@%p (len %u) hint %u from remote %s",
			       result->resp_buf, result->resp_buf->len, result->next_record_hint,
			       bt_conn_dst_str(conn));

		/*
		 * Focus to get BT_SDP_ATTR_PROTO_DESC_LIST attribute item to
		 * get HFPHF Server Channel Number operating on RFCOMM protocol.
		 */
		err = bt_sdp_get_proto_param(result->resp_buf, BT_SDP_PROTO_RFCOMM, &param);
		if (err < 0) {
			bt_shell_error("Error getting Server CN, err %d", err);
			goto done;
		}
		bt_shell_print("HFPHF Server CN param 0x%04x", param);

		err = bt_sdp_get_profile_version(result->resp_buf, BT_SDP_HANDSFREE_SVCLASS,
						 &version);
		if (err < 0) {
			bt_shell_error("Error getting profile version, err %d", err);
			goto done;
		}
		bt_shell_print("HFP version param 0x%04x", version);

		/*
		 * Focus to get BT_SDP_ATTR_SUPPORTED_FEATURES attribute item to
		 * get profile Supported Features mask.
		 */
		err = bt_sdp_get_features(result->resp_buf, &features);
		if (err < 0) {
			bt_shell_error("Error getting HFPHF Features, err %d", err);
			goto done;
		}
		bt_shell_print("HFPHF Supported Features param 0x%04x", features);
	} else {
		bt_shell_print("No SDP HFPHF data from remote %s", bt_conn_dst_str(conn));
	}
done:
	return BT_SDP_DISCOVER_UUID_CONTINUE;
}

static uint8_t sdp_a2src_user(struct bt_conn *conn, struct bt_sdp_client_result *result,
			      const struct bt_sdp_discover_params *params)
{
	uint16_t param, version;
	uint16_t features;
	int err;

	if (result == NULL || result->resp_buf == NULL) {
		bt_shell_print("No SDP A2SRC data from remote %s", bt_conn_dst_str(conn));
		goto done;
	}

	bt_shell_print("SDP A2SRC data@%p (len %u) hint %u from remote %s",
		       result->resp_buf, result->resp_buf->len, result->next_record_hint,
		       bt_conn_dst_str(conn));

	/*
	 * Focus to get BT_SDP_ATTR_PROTO_DESC_LIST attribute item to
	 * get A2SRC Server PSM Number.
	 */
	err = bt_sdp_get_proto_param(result->resp_buf, BT_SDP_PROTO_L2CAP, &param);
	if (err < 0) {
		bt_shell_error("A2SRC PSM Number not found, err %d", err);
		goto done;
	}

	bt_shell_print("A2SRC Server PSM Number param 0x%04x", param);

	err = bt_sdp_get_proto_param(result->resp_buf, BT_UUID_AVDTP_VAL, &version);
	if (err < 0) {
		bt_shell_error("A2SRC AVDTP version not found, err %d", err);
		goto done;
	}

	bt_shell_print("A2SRC Server AVDTP version 0x%04x", version);

	/*
	 * Focus to get BT_SDP_ATTR_PROFILE_DESC_LIST attribute item to
	 * get profile version number.
	 */
	err = bt_sdp_get_profile_version(result->resp_buf, BT_SDP_ADVANCED_AUDIO_SVCLASS, &version);
	if (err < 0) {
		bt_shell_error("A2SRC version not found, err %d", err);
		goto done;
	}
	bt_shell_print("A2SRC version param 0x%04x", version);

	/*
	 * Focus to get BT_SDP_ATTR_SUPPORTED_FEATURES attribute item to
	 * get profile supported features mask.
	 */
	err = bt_sdp_get_features(result->resp_buf, &features);
	if (err < 0) {
		bt_shell_error("A2SRC Features not found, err %d", err);
		goto done;
	}
	bt_shell_print("A2SRC Supported Features param 0x%04x", features);

done:
	return BT_SDP_DISCOVER_UUID_CONTINUE;
}

static uint8_t sdp_a2snk_user(struct bt_conn *conn, struct bt_sdp_client_result *result,
			      const struct bt_sdp_discover_params *params)
{
	uint16_t param, version;
	uint16_t features;
	int err;

	if (result == NULL || result->resp_buf == NULL) {
		bt_shell_print("No SDP A2SNK data from remote %s", bt_conn_dst_str(conn));
		goto done;
	}

	bt_shell_print("SDP A2SNK data@%p (len %u) hint %u from remote %s",
		       result->resp_buf, result->resp_buf->len, result->next_record_hint,
		       bt_conn_dst_str(conn));

	/*
	 * Focus to get BT_SDP_ATTR_PROTO_DESC_LIST attribute item to
	 * get A2SNK Server PSM Number.
	 */
	err = bt_sdp_get_proto_param(result->resp_buf, BT_SDP_PROTO_L2CAP, &param);
	if (err < 0) {
		bt_shell_error("A2SNK PSM Number not found, err %d", err);
		goto done;
	}

	bt_shell_print("A2SNK Server PSM Number param 0x%04x", param);

	err = bt_sdp_get_proto_param(result->resp_buf, BT_UUID_AVDTP_VAL, &version);
	if (err < 0) {
		bt_shell_error("A2SNK AVDTP version not found, err %d", err);
		goto done;
	}

	bt_shell_print("A2SNK Server AVDTP version 0x%04x", version);

	/*
	 * Focus to get BT_SDP_ATTR_PROFILE_DESC_LIST attribute item to
	 * get profile version number.
	 */
	err = bt_sdp_get_profile_version(result->resp_buf, BT_SDP_ADVANCED_AUDIO_SVCLASS, &version);
	if (err < 0) {
		bt_shell_error("A2SNK version not found, err %d", err);
		goto done;
	}
	bt_shell_print("A2SNK version param 0x%04x", version);

	/*
	 * Focus to get BT_SDP_ATTR_SUPPORTED_FEATURES attribute item to
	 * get profile supported features mask.
	 */
	err = bt_sdp_get_features(result->resp_buf, &features);
	if (err < 0) {
		bt_shell_error("A2SNK Features not found, err %d", err);
		goto done;
	}
	bt_shell_print("A2SNK Supported Features param 0x%04x", features);

done:
	return BT_SDP_DISCOVER_UUID_CONTINUE;
}

static uint8_t sdp_avrcp_user(struct bt_conn *conn, struct bt_sdp_client_result *result,
			      const struct bt_sdp_discover_params *params)
{
	uint16_t param, version;
	uint16_t features;
	int err;

	if (result == NULL || result->resp_buf == NULL) {
		bt_shell_print("No SDP AVRCP data from remote %s", bt_conn_dst_str(conn));
		return BT_SDP_DISCOVER_UUID_CONTINUE;
	}

	bt_shell_print("SDP AVRCP data@%p (len %u) hint %u from remote %s",
		       result->resp_buf, result->resp_buf->len, result->next_record_hint,
		       bt_conn_dst_str(conn));

	err = bt_sdp_get_proto_param(result->resp_buf, BT_SDP_PROTO_L2CAP, &param);
	if (err < 0) {
		bt_shell_error("AVRCP PSM not found, err %d", err);
		goto done;
	}
	bt_shell_print("AVRCP L2CAP PSM param 0x%04x", param);

	err = bt_sdp_get_profile_version(result->resp_buf, BT_SDP_AV_REMOTE_SVCLASS, &version);
	if (err < 0) {
		bt_shell_error("AVRCP version not found, err %d", err);
		goto done;
	}
	bt_shell_print("AVRCP version param 0x%04x", version);

	err = bt_sdp_get_features(result->resp_buf, &features);
	if (err < 0) {
		bt_shell_error("AVRCP Features not found, err %d", err);
		goto done;
	}
	bt_shell_print("AVRCP Supported Features param 0x%04x", features);

done:
	return BT_SDP_DISCOVER_UUID_CONTINUE;
}

static uint8_t sdp_pnp_user(struct bt_conn *conn, struct bt_sdp_client_result *result,
			    const struct bt_sdp_discover_params *params)
{
	uint16_t vendor_id, product_id;
	int err;

	if ((result != NULL) && (result->resp_buf != NULL)) {
		bt_shell_print("SDP PNP data@%p (len %u) hint %u from remote %s", result->resp_buf,
			       result->resp_buf->len, result->next_record_hint,
			       bt_conn_dst_str(conn));

		err = bt_sdp_get_vendor_id(result->resp_buf, &vendor_id);
		if (err < 0) {
			bt_shell_error("PNP vendor id not found, err %d", err);
			goto done;
		}

		bt_shell_print("PNP vendor id param 0x%04x", vendor_id);

		err = bt_sdp_get_product_id(result->resp_buf, &product_id);
		if (err < 0) {
			bt_shell_error("PNP product id not found, err %d", err);
			goto done;
		}

		bt_shell_print("PNP product id param 0x%04x", product_id);
	} else {
		bt_shell_print("No SDP PNP data from remote %s", bt_conn_dst_str(conn));
	}
done:
	return BT_SDP_DISCOVER_UUID_CONTINUE;
}

static struct bt_sdp_discover_params discov_general = {
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.uuid = BT_UUID_DECLARE_16(BT_SDP_PROTO_L2CAP),
	.func = sdp_discover_general,
	.pool = &sdp_client_pool,
};

static struct bt_sdp_discover_params discov_hfpag = {
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.uuid = BT_UUID_DECLARE_16(BT_SDP_HANDSFREE_AGW_SVCLASS),
	.func = sdp_hfp_ag_user,
	.pool = &sdp_client_pool,
};

static struct bt_sdp_discover_params discov_hfphf = {
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.uuid = BT_UUID_DECLARE_16(BT_SDP_HANDSFREE_SVCLASS),
	.func = sdp_hfp_hf_user,
	.pool = &sdp_client_pool,
};

static struct bt_sdp_discover_params discov_a2src = {
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.uuid = BT_UUID_DECLARE_16(BT_SDP_AUDIO_SOURCE_SVCLASS),
	.func = sdp_a2src_user,
	.pool = &sdp_client_pool,
};

static struct bt_sdp_discover_params discov_a2snk = {
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.uuid = BT_UUID_DECLARE_16(BT_SDP_AUDIO_SINK_SVCLASS),
	.func = sdp_a2snk_user,
	.pool = &sdp_client_pool,
};

static struct bt_sdp_discover_params discov_pnp = {
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.uuid = BT_UUID_DECLARE_16(BT_SDP_PNP_INFO_SVCLASS),
	.func = sdp_pnp_user,
	.pool = &sdp_client_pool,
};

static struct bt_sdp_discover_params discov_avrcp_ct = {
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.uuid = BT_UUID_DECLARE_16(BT_SDP_AV_REMOTE_CONTROLLER_SVCLASS),
	.func = sdp_avrcp_user,
	.pool = &sdp_client_pool,
};

static struct bt_sdp_discover_params discov_avrcp_tg = {
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.uuid = BT_UUID_DECLARE_16(BT_SDP_AV_REMOTE_TARGET_SVCLASS),
	.func = sdp_avrcp_user,
	.pool = &sdp_client_pool,
};

static int cmd_sdp_find_record(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	const char *action;
	struct bt_sdp_discover_params *discov;

	if (!default_conn) {
		shell_print(sh, "Not connected");
		return -ENOEXEC;
	}

	if (argc == 1) {
		discov = &discov_general;
		action = "l2cap";
		goto discover;
	}

	action = argv[1];

	if (!strcmp(action, "HFPAG")) {
		discov = &discov_hfpag;
	} else if (!strcmp(action, "HFPHF")) {
		discov = &discov_hfphf;
	} else if (!strcmp(action, "A2SRC")) {
		discov = &discov_a2src;
	} else if (!strcmp(action, "A2SNK")) {
		discov = &discov_a2snk;
	} else if (!strcmp(action, "AVRCP_CT")) {
		discov = &discov_avrcp_ct;
	} else if (!strcmp(action, "AVRCP_TG")) {
		discov = &discov_avrcp_tg;
	} else if (!strcmp(action, "PNP")) {
		discov = &discov_pnp;
	} else {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

discover:
	shell_print(sh, "SDP UUID \'%s\' gets applied", action);

	err = bt_sdp_discover(default_conn, discov);
	if (err) {
		shell_error(sh, "SDP discovery failed: err %d", err);
		return -ENOEXEC;
	}

	shell_print(sh, "SDP discovery started");

	return 0;
}

static void bond_info(const struct bt_br_bond_info *info, void *user_data)
{
	int *bond_count = user_data;

	bt_shell_print("Remote Identity: %s", bt_addr_str(&info->addr));
	(*bond_count)++;
}

static int cmd_bonds(const struct shell *sh, size_t argc, char *argv[])
{
	int bond_count = 0;

	shell_print(sh, "Bonded devices:");
	bt_br_foreach_bond(bond_info, &bond_count);
	shell_print(sh, "Total %d", bond_count);

	return 0;
}

static int cmd_clear(const struct shell *sh, size_t argc, char *argv[])
{
	bt_addr_t addr;
	int err;

	if (strcmp(argv[1], "all") == 0) {
		err = bt_br_unpair(NULL);
		if (err) {
			shell_error(sh, "Failed to clear pairings (err %d)", err);
			return err;
		}

		shell_print(sh, "Pairings successfully cleared");
		return 0;
	}

	err = bt_addr_from_str(argv[1], &addr);
	if (err) {
		shell_print(sh, "Invalid address");
		return err;
	}

	err = bt_br_unpair(&addr);
	if (err) {
		shell_error(sh, "Failed to clear pairing (err %d)", err);
	} else {
		shell_print(sh, "Pairing successfully cleared");
	}

	return err;
}

static int cmd_select(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_conn *conn;
	bt_addr_t addr;
	int err;

	err = bt_addr_from_str(argv[1], &addr);
	if (err) {
		shell_error(sh, "Invalid peer address (err %d)", err);
		return err;
	}

	conn = bt_conn_lookup_addr_br(&addr);
	if (!conn) {
		shell_error(sh, "No matching connection found");
		return -ENOEXEC;
	}

	bt_conn_drop(&default_conn);
	default_conn = bt_conn_take(&conn);

	shell_print(sh, "Selected conn is now: %s", bt_conn_dst_str(default_conn));

	return 0;
}

static const char *get_conn_type_str(uint8_t type)
{
	switch (type) {
	case BT_CONN_TYPE_LE: return "LE";
	case BT_CONN_TYPE_BR: return "BR/EDR";
	case BT_CONN_TYPE_SCO: return "SCO";
	default: return "Invalid";
	}
}

static const char *get_conn_role_str(uint8_t role)
{
	switch (role) {
	case BT_CONN_ROLE_CENTRAL: return "central";
	case BT_CONN_ROLE_PERIPHERAL: return "peripheral";
	default: return "Invalid";
	}
}

static int cmd_info(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_conn *conn = NULL;
	struct bt_conn_info info;
	bt_addr_t addr;
	int err;

	if (argc > 1) {
		err = bt_addr_from_str(argv[1], &addr);
		if (err) {
			shell_error(sh, "Invalid peer address (err %d)", err);
			return err;
		}
		conn = bt_conn_lookup_addr_br(&addr);
	} else {
		if (default_conn) {
			conn = bt_conn_ref(default_conn);
		}
	}

	if (!conn) {
		shell_error(sh, "Not connected");
		return -ENOEXEC;
	}

	err = bt_conn_get_info(conn, &info);
	if (err) {
		shell_print(sh, "Failed to get info");
		goto done;
	}

	shell_print(sh, "Type: %s, Role: %s, Id: %u",
		    get_conn_type_str(info.type),
		    get_conn_role_str(info.role),
		    info.id);

	if (info.type == BT_CONN_TYPE_BR) {
		shell_print(sh, "Peer address %s", bt_addr_str(info.br.dst));
	}

done:
	bt_conn_unref(conn);

	return err;
}

void br_role_changed(struct bt_conn *conn, uint8_t status)
{
	struct bt_conn_info info;
	int err;

	bt_shell_print("Role changed (HCI status 0x%02x)", status);

	err = bt_conn_get_info(conn, &info);
	if (err) {
		bt_shell_print("Failed to get info");
		return;
	}

	bt_shell_print("Current role is: %s", get_conn_role_str(info.role));
}

void br_packet_type_changed(struct bt_conn *conn, uint8_t status,
			    uint16_t packet_type)
{
	bt_shell_print("Packet type changed (HCI status 0x%02x) packet_type 0x%04x",
		       status, packet_type);
}

static int cmd_change_packet_type(const struct shell *sh, size_t argc, char *argv[])
{
	uint16_t packet_type;
	int err;

	if (default_conn == NULL) {
		shell_print(sh, "Not connected");
		return -ENOEXEC;
	}

	/* Start with all EDR types disabled (all NO_* bits set) */
	packet_type = BT_HCI_ACL_PKT_TYPE_NO_2DH1 | BT_HCI_ACL_PKT_TYPE_NO_3DH1 |
		      BT_HCI_ACL_PKT_TYPE_NO_2DH3 | BT_HCI_ACL_PKT_TYPE_NO_3DH3 |
		      BT_HCI_ACL_PKT_TYPE_NO_2DH5 | BT_HCI_ACL_PKT_TYPE_NO_3DH5;

	for (size_t i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "DM1")) {
			packet_type |= BT_HCI_ACL_PKT_TYPE_DM1;
		} else if (!strcmp(argv[i], "DH1")) {
			packet_type |= BT_HCI_ACL_PKT_TYPE_DH1;
		} else if (!strcmp(argv[i], "DM3")) {
			packet_type |= BT_HCI_ACL_PKT_TYPE_DM3;
		} else if (!strcmp(argv[i], "DH3")) {
			packet_type |= BT_HCI_ACL_PKT_TYPE_DH3;
		} else if (!strcmp(argv[i], "DM5")) {
			packet_type |= BT_HCI_ACL_PKT_TYPE_DM5;
		} else if (!strcmp(argv[i], "DH5")) {
			packet_type |= BT_HCI_ACL_PKT_TYPE_DH5;
		} else if (!strcmp(argv[i], "2-DH1")) {
			packet_type &= ~BT_HCI_ACL_PKT_TYPE_NO_2DH1;
		} else if (!strcmp(argv[i], "3-DH1")) {
			packet_type &= ~BT_HCI_ACL_PKT_TYPE_NO_3DH1;
		} else if (!strcmp(argv[i], "2-DH3")) {
			packet_type &= ~BT_HCI_ACL_PKT_TYPE_NO_2DH3;
		} else if (!strcmp(argv[i], "3-DH3")) {
			packet_type &= ~BT_HCI_ACL_PKT_TYPE_NO_3DH3;
		} else if (!strcmp(argv[i], "2-DH5")) {
			packet_type &= ~BT_HCI_ACL_PKT_TYPE_NO_2DH5;
		} else if (!strcmp(argv[i], "3-DH5")) {
			packet_type &= ~BT_HCI_ACL_PKT_TYPE_NO_3DH5;
		} else {
			shell_error(sh, "Unknown packet type: %s", argv[i]);
			shell_help(sh);
			return SHELL_CMD_HELP_PRINTED;
		}
	}

	shell_print(sh, "Changing packet type to 0x%04x", packet_type);

	err = bt_conn_br_change_packet_type(default_conn, packet_type);
	if (err != 0) {
		shell_error(sh, "Failed to change packet type (err %d)", err);
		return -ENOEXEC;
	}

	return 0;
}

static int cmd_switch_role(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	const char *action;
	uint8_t role;

	if (!default_conn) {
		shell_print(sh, "Not connected");
		return -ENOEXEC;
	}

	action = argv[1];

	if (!strcmp(action, "central")) {
		role = BT_HCI_ROLE_CENTRAL;
	} else if (!strcmp(action, "peripheral")) {
		role = BT_HCI_ROLE_PERIPHERAL;
	} else {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	err = bt_conn_br_switch_role(default_conn, role);

	if (err) {
		shell_error(sh, "fail to change role (err %d)", err);
	}

	return 0;
}

static int cmd_set_role_switchable(const struct shell *sh, size_t argc, char *argv[])
{
	int err = 0;
	bool enable;

	if (!default_conn) {
		shell_print(sh, "Not connected");
		return -ENOEXEC;
	}

	enable = shell_strtobool(argv[1], 10, &err);
	if (err) {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	err = bt_conn_br_set_role_switch_enable(default_conn, enable);

	if (err) {
		shell_error(sh, "fail to set role switchable (err %d)", err);
	} else {
		shell_print(sh, "success");
	}

	return 0;
}

#if defined(CONFIG_BT_POWER_MODE_CONTROL)
static int cmd_set_sniff_mode(const struct shell *sh, size_t argc, char *argv[])
{
	const char *action;
	int err = 0;

	action = argv[1];
	if (!default_conn) {
		shell_print(sh, "Not connected");
		return -ENOEXEC;
	}

	if (!strcmp(action, "on")) {
		uint16_t min_interval;
		uint16_t max_interval;
		uint16_t attempt;
		uint16_t timeout;

		min_interval = atoi(argv[2]);
		max_interval = atoi(argv[3]);
		attempt = atoi(argv[4]);
		timeout = atoi(argv[5]);
		err = bt_conn_br_enter_sniff_mode(default_conn, min_interval, max_interval, attempt,
						  timeout);
		if (err) {
			shell_print(sh, "request enter sniff mode, err:%d", err);
		} else {
			shell_print(sh,
				    "request enter sniff mode, min_interval:%d, max_interval:%d, "
				    "attempt:%d, timeout:%d",
				    min_interval, max_interval, attempt, timeout);
		}
	} else if (!strcmp(action, "off")) {
		err = bt_conn_br_exit_sniff_mode(default_conn);
		if (err) {
			shell_print(sh, "request enter active mode, err:%d", err);
		} else {
			shell_print(sh, "request enter active mode success");
		}
	} else {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	return 0;
}
#endif

static int cmd_get_class_of_device(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	uint32_t cod;

	err = bt_br_get_class_of_device(&cod);
	if (err != 0) {
		shell_error(sh, "fail to get cod (err %d)", err);
		return err;
	}

	shell_print(sh, "get cod:0x%06x success", cod);
	return 0;
}

static int cmd_set_class_of_device(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	uint32_t cod;

	cod = strtoul(argv[1], NULL, 16);

	err = bt_br_set_class_of_device(cod);
	if (err != 0) {
		shell_error(sh, "fail to set cod (err %d)", err);
		return err;
	}

	shell_print(sh, "set cod:0x%06x success", cod);
	return 0;
}

#if defined(CONFIG_BT_L2CAP_CONNLESS)
static void connless_recv(struct bt_conn *conn, uint16_t psm, struct net_buf *buf)
{
	bt_shell_print("Incoming connectionless data psm 0x%04x len %u", psm, buf->len);

	if (buf->len > 0) {
		bt_shell_hexdump(buf->data, buf->len);
	}
}

static struct bt_l2cap_br_connless_cb connless_cb = {
	.recv = connless_recv,
};

static int cmd_l2cap_connless_reg(const struct shell *sh, size_t argc, char *argv[])
{
	int err;
	uint16_t psm;

	psm = (uint16_t)strtoul(argv[1], NULL, 16);
	shell_print(sh, "Register connectionless callbacks with PSM 0x%04x", psm);

	connless_cb.psm = psm;

	if (argc > 2) {
		connless_cb.sec_level = (bt_security_t)strtoul(argv[2], NULL, 0);
	} else {
		connless_cb.sec_level = BT_SECURITY_L1;
	}

	err = bt_l2cap_br_connless_register(&connless_cb);
	if (err) {
		shell_error(sh, "Failed to register connectionless callback: %d", err);
		return err;
	}

	return 0;
}

static int cmd_l2cap_connless_unreg(const struct shell *sh, size_t argc, char *argv[])
{
	int err;

	err = bt_l2cap_br_connless_unregister(&connless_cb);
	if (err) {
		shell_error(sh, "Failed to unregister connectionless callback: %d", err);
		return err;
	}

	return 0;
}

static int cmd_l2cap_connless_send(const struct shell *sh, size_t argc, char *argv[])
{
	static uint8_t buf_data[DATA_BREDR_MTU];
	int err, len = DATA_BREDR_MTU;
	struct net_buf *buf;
	uint16_t psm;

	psm = (uint16_t)strtoul(argv[1], NULL, 16);

	len = (int)strtoul(argv[2], NULL, 10);
	if (len > DATA_BREDR_MTU) {
		shell_error(sh, "Length exceeds TX MAX length for the channel");
		return -ENOEXEC;
	}

	buf = net_buf_alloc(&data_tx_pool, K_SECONDS(2));
	if (!buf) {
		shell_error(sh, "Allocation timeout, stopping TX");
		return -EAGAIN;
	}
	net_buf_reserve(buf, BT_L2CAP_CONNLESS_RESERVE);
	for (int i = 0; i < len; i++) {
		buf_data[i] = (uint8_t)i;
	}

	net_buf_add_mem(buf, buf_data, len);

	shell_print(sh, "Sending connectionless data with PSM 0x%04x", psm);
	err = bt_l2cap_br_connless_send(default_conn, psm, buf);
	if (err < 0) {
		shell_error(sh, "Unable to send connectionless data: %d", err);
		net_buf_unref(buf);
		return -ENOEXEC;
	}

	return 0;
}
#endif /* CONFIG_BT_L2CAP_CONNLESS */

static int cmd_write_eir_name(const struct shell *sh, size_t argc, char *argv[])
{
	const char *name = bt_get_name();
	size_t len = strlen(name);
	struct bt_data eir[] = {
		BT_DATA(BT_DATA_NAME_COMPLETE, name, len),
	};
	int err;

	err = bt_br_write_eir(eir, ARRAY_SIZE(eir), true);
	if (err != 0) {
		shell_error(sh, "Failed to write EIR (err %d)", err);
		return err;
	}

	shell_print(sh, "EIR written with device name: %s", name);
	return 0;
}

static int cmd_set_channel_classification(const struct shell *sh, size_t argc, char *argv[])
{
	uint8_t bit_map[10] = {0};
	size_t len = strlen(argv[1]);
	int err;

	ARG_UNUSED(argc);

	if (len != (sizeof(bit_map) * 2U)) {
		shell_error(sh, "Invalid channel classification, expected %zu hex digits",
			    sizeof(bit_map) * 2U);
		return -ENOEXEC;
	}

	if (hex2bin(argv[1], len, bit_map, sizeof(bit_map)) != sizeof(bit_map)) {
		shell_error(sh, "Invalid channel classification, expected %zu hex digits",
			    sizeof(bit_map) * 2U);
		return -ENOEXEC;
	}
	sys_mem_swap(bit_map, sizeof(bit_map));

	err = bt_br_set_channel_classification(bit_map);
	if (err != 0) {
		shell_error(sh, "Failed to set channel classification (err %d)", err);
		return err;
	}

	bit_map[9] &= BIT_MASK(7);
	shell_print(sh, "Channel classification set to:");
	shell_hexdump(sh, bit_map, sizeof(bit_map));
	return 0;
}

static int cmd_default_handler(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 1) {
		shell_help(sh);
		return SHELL_CMD_HELP_PRINTED;
	}

	shell_error(sh, "%s unknown parameter: %s", argv[0], argv[1]);

	return -EINVAL;
}

#define HELP_NONE "[none]"
#define HELP_ADDR "<address: XX:XX:XX:XX:XX:XX>"
#define HELP_REG                                                      \
	"<psm> <mode: none, ret, fc, eret, stream> [hold_credit] "    \
	"[mode_optional] [extended_control]"

#define HELP_CONN                                                     \
	"<psm> <mode: none, ret, fc, eret, stream> [hold_credit] "    \
	"[mode_optional] [extended_control]"

#define HELP_PSCAN_PARAM                                                                           \
	"<interval: scan interval in units of 0.625 ms> "                                          \
	"<window: window in units of 0.625 ms> "                                                   \
	"<type: 0 for standard, 1 for interlaced>"

#define HELP_ISCAN_PARAM                                                                           \
	"[<interval: scan interval in units of 0.625 ms> "                                         \
	"<window: window in units of 0.625 ms> "                                                   \
	"<type: 0 for standard, 1 for interlaced>]"

#if defined(CONFIG_BT_TESTING)
SHELL_STATIC_SUBCMD_SET_CREATE(echo_cmds,
	SHELL_CMD_ARG(register, NULL, HELP_NONE, cmd_l2cap_echo_reg, 1, 0),
	SHELL_CMD_ARG(unregister, NULL, HELP_NONE, cmd_l2cap_echo_unreg, 1, 0),
	SHELL_CMD_ARG(req, NULL, "<length of data>", cmd_l2cap_echo_req, 2, 0),
	SHELL_CMD_ARG(rsp, NULL, "<identifier> <length of data>", cmd_l2cap_echo_rsp, 3, 0),
	SHELL_SUBCMD_SET_END
);
#endif /* CONFIG_BT_TESTING */

#if defined(CONFIG_BT_L2CAP_CONNLESS)
SHELL_STATIC_SUBCMD_SET_CREATE(connless_cmds,
	SHELL_CMD_ARG(register, NULL, "<psm> [sec level]", cmd_l2cap_connless_reg, 2, 1),
	SHELL_CMD_ARG(unregister, NULL, HELP_NONE, cmd_l2cap_connless_unreg, 1, 0),
	SHELL_CMD_ARG(send, NULL, "<psm> <length of data>", cmd_l2cap_connless_send, 3, 0),
	SHELL_SUBCMD_SET_END
);
#endif /* CONFIG_BT_L2CAP_CONNLESS */

SHELL_STATIC_SUBCMD_SET_CREATE(l2cap_cmds,
#if defined(CONFIG_BT_L2CAP_RET_FC)
	SHELL_CMD_ARG(register, NULL, HELP_REG, cmd_l2cap_register, 3, 3),
	SHELL_CMD_ARG(connect, NULL, HELP_CONN, cmd_l2cap_connect, 3, 3),
#else
	SHELL_CMD_ARG(register, NULL, "<psm>", cmd_l2cap_register, 2, 0),
	SHELL_CMD_ARG(connect, NULL, "<psm>", cmd_l2cap_connect, 2, 0),
#endif /* CONFIG_BT_L2CAP_RET_FC */
	SHELL_CMD_ARG(disconnect, NULL, HELP_NONE, cmd_l2cap_disconnect, 1, 0),
	SHELL_CMD_ARG(send, NULL, "[number of packets] [length of packet(s)]",
		      cmd_l2cap_send, 1, 2),
#if defined(CONFIG_BT_L2CAP_RET_FC)
	SHELL_CMD_ARG(credits, NULL, HELP_NONE, cmd_l2cap_credits, 1, 0),
#endif /* CONFIG_BT_L2CAP_RET_FC */
#if defined(CONFIG_BT_TESTING)
	SHELL_CMD(echo, &echo_cmds, "L2CAP BR ECHO commands", cmd_default_handler),
#endif /* CONFIG_BT_TESTING */
#if defined(CONFIG_BT_L2CAP_CONNLESS)
	SHELL_CMD(connless, &connless_cmds, "L2CAP connectionless commands", cmd_default_handler),
#endif /* CONFIG_BT_L2CAP_CONNLESS */
	SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(br_cmds,
#if defined(CONFIG_BT_ATT_BR)
	SHELL_CMD_ARG(att-connect, NULL, HELP_NONE, cmd_att_connect, 1, 0),
	SHELL_CMD_ARG(att-disconnect, NULL, HELP_NONE, cmd_att_disconnect, 1, 0),
#endif /* CONFIG_BT_ATT_BR */
	SHELL_CMD_ARG(auth-pincode, NULL, "<pincode>", cmd_auth_pincode, 2, 0),
	SHELL_CMD_ARG(connect, NULL, "<address>", cmd_connect, 2, 0),
	SHELL_CMD_ARG(bonds, NULL, HELP_NONE, cmd_bonds, 1, 0),
	SHELL_CMD_ARG(change-packet-type, NULL,
		      "<[DM1] [DH1] [DM3] [DH3] [DM5] [DH5] "
		      "[2-DH1] [3-DH1] [2-DH3] [3-DH3] [2-DH5] [3-DH5]>",
		      cmd_change_packet_type, 2, 11),
	SHELL_CMD_ARG(clear, NULL, "[all] ["HELP_ADDR"]", cmd_clear, 2, 0),
	SHELL_CMD_ARG(select, NULL, HELP_ADDR, cmd_select, 2, 0),
	SHELL_CMD_ARG(info, NULL, HELP_ADDR, cmd_info, 1, 1),
	SHELL_CMD_ARG(discovery, NULL, "<value: on, off> [length: 1-48] [mode: limited]",
		      cmd_discovery, 2, 2),
	SHELL_CMD_ARG(iscan, NULL, "<value: on, off> [mode: limited]",
		      cmd_discoverable, 2, 1),
	SHELL_CMD_ARG(iscan-param, NULL, HELP_ISCAN_PARAM, cmd_iscan_param, 1, 3),
	SHELL_CMD(l2cap, &l2cap_cmds, HELP_NONE, cmd_default_handler),
	SHELL_CMD_ARG(oob, NULL, NULL, cmd_oob, 1, 0),
	SHELL_CMD_ARG(pscan, NULL, "<value: on, off> [central/peripheral]", cmd_connectable, 2, 1),
	SHELL_CMD_ARG(auto_reject_conn, NULL, "<value: on, off>", cmd_auto_reject_conn, 2, 0),
	SHELL_CMD_ARG(pscan-mode, NULL, "<mode: r0, fr1, mr1, sr1, fr2, sr2>",
		      cmd_pscan_mode, 2, 0),
	SHELL_CMD_ARG(pscan-param, NULL, HELP_PSCAN_PARAM, cmd_pscan_param, 4, 0),
	SHELL_CMD_ARG(sdp-find, NULL, "[HFPAG, HFPHF, A2SRC, A2SNK, PNP, AVRCP_CT, AVRCP_TG]",
		      cmd_sdp_find_record, 1, 1),
	SHELL_CMD_ARG(switch-role, NULL, "<value: central, peripheral>", cmd_switch_role, 2, 0),
	SHELL_CMD_ARG(set-role-switchable, NULL, "<value: enable, disable>",
		      cmd_set_role_switchable, 2, 0),
#if defined(CONFIG_BT_POWER_MODE_CONTROL)
	SHELL_CMD_ARG(set_sniff_mode, NULL,
		      "<value:on, off> [min_interval] [max_interval] [attempt] [timeout]",
		      cmd_set_sniff_mode, 2, 4),
#endif
	SHELL_CMD_ARG(cod-get, NULL, HELP_NONE, cmd_get_class_of_device, 1, 0),
	SHELL_CMD_ARG(cod-set, NULL, "<cod>", cmd_set_class_of_device, 2, 0),
	SHELL_CMD_ARG(write-eir-name, NULL, HELP_NONE, cmd_write_eir_name, 1, 0),
	SHELL_CMD_ARG(set-channel-classification, NULL,
		      "<channel-classification: XXXXXXXXXXXXXXXXXXXX> (78-0)",
		      cmd_set_channel_classification, 2, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_ARG_REGISTER(br, &br_cmds, "Bluetooth BR/EDR shell commands", cmd_default_handler, 1, 1);
