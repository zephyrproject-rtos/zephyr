/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/classic/classic.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_error_hook.h>

#include "host/hci_core.h"
#include "host/settings.h"

#define DT_DRV_COMPAT zephyr_bt_hci_test

/* Large enough for the return parameters of initialization commands that are
 * irrelevant to these tests.
 */
#define GENERIC_RP_SIZE 64U

/* The data packets the controller takes: the smallest size an LE controller
 * may have, and a few of them.
 */
#define LE_ACL_MAX_LEN 27U
#define LE_ACL_MAX_NUM 3U

struct cmd_handler {
	uint16_t opcode;
	uint8_t len;
	void (*handler)(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode);
};

static void evt_create(struct net_buf *buf, uint8_t evt, uint8_t len)
{
	struct bt_hci_evt_hdr *hdr;

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->evt = evt;
	hdr->len = len;
}

static void *cmd_complete(struct net_buf **buf, uint8_t plen, uint16_t opcode)
{
	struct bt_hci_evt_cmd_complete *cc;

	*buf = bt_buf_get_evt(BT_HCI_EVT_CMD_COMPLETE, false, K_FOREVER);
	evt_create(*buf, BT_HCI_EVT_CMD_COMPLETE, sizeof(*cc) + plen);
	cc = net_buf_add(*buf, sizeof(*cc));
	cc->ncmd = 1U;
	cc->opcode = sys_cpu_to_le16(opcode);

	return net_buf_add(*buf, plen);
}

static struct net_buf *cmd_status(uint8_t status, uint16_t opcode)
{
	struct bt_hci_evt_cmd_status *cs;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_CMD_STATUS, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_CMD_STATUS, sizeof(*cs));
	cs = net_buf_add(buf, sizeof(*cs));
	cs->status = status;
	cs->ncmd = 1U;
	cs->opcode = sys_cpu_to_le16(opcode);

	return buf;
}

static void generic_success(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode)
{
	struct bt_hci_evt_cc_status *rp;

	ARG_UNUSED(buf);

	rp = cmd_complete(evt, len, opcode);
	(void)memset(rp, 0, len);
	rp->status = BT_HCI_ERR_SUCCESS;
}

static void read_local_features(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				uint16_t opcode)
{
	struct bt_hci_rp_read_local_features *rp;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->features, 0, sizeof(rp->features));
	/* LE supported, and BR/EDR not supported without CONFIG_BT_CLASSIC */
	rp->features[4] = BIT(6) | (IS_ENABLED(CONFIG_BT_CLASSIC) ? 0U : BIT(5));
}

static void read_supported_commands(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				    uint16_t opcode)
{
	struct bt_hci_rp_read_supported_commands *rp;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->commands, 0xFF, sizeof(rp->commands));
}

static void read_bd_addr(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode)
{
	struct bt_hci_rp_read_bd_addr *rp;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(&rp->bdaddr, 0x11, sizeof(rp->bdaddr));
}

static void le_read_local_features(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				   uint16_t opcode)
{
	struct bt_hci_rp_le_read_local_features *rp;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->features, 0, sizeof(rp->features));
	rp->features[0] = BIT(BT_LE_FEAT_BIT_CONN_PARAM_REQ);
}

static void le_read_buffer_size(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size *rp;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->le_max_len = sys_cpu_to_le16(LE_ACL_MAX_LEN);
	rp->le_max_num = LE_ACL_MAX_NUM;
}

static void le_read_supp_states(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				uint16_t opcode)
{
	struct bt_hci_rp_le_read_supp_states *rp;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->le_states, 0xFF, sizeof(rp->le_states));
}

/* A vendor command whose response is longer than the Host is configured to
 * receive, although it fits an HCI event.
 */
#define TEST_OP_LONG_RSP BT_OP(BT_OGF_VS, 0x03ff)
#define LONG_RSP_SIZE    200U

BUILD_ASSERT(IS_ENABLED(CONFIG_BT_EXT_ADV) || IS_ENABLED(CONFIG_BT_CLASSIC) ||
	     LONG_RSP_SIZE > CONFIG_BT_BUF_EVT_RX_SIZE);

/* A vendor command that the driver takes a while to send, as one does that has
 * to wait for the controller to take it.
 */
#define TEST_OP_SLOW_SEND BT_OP(BT_OGF_VS, 0x03fe)
#define SLOW_SEND_TIME    K_MSEC(50)

/* The event buffers of the Host are too small for the long response, so the
 * driver hands it over in a buffer of its own.
 */
#define LONG_RSP_EVT_SIZE BT_BUF_EVT_SIZE(sizeof(struct bt_hci_evt_cmd_complete) + LONG_RSP_SIZE)

NET_BUF_POOL_FIXED_DEFINE(long_rsp_pool, 1, LONG_RSP_EVT_SIZE, 0, NULL);

static void long_rsp(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode)
{
	struct bt_hci_evt_cmd_complete *cc;
	struct bt_hci_evt_cc_status *rp;

	ARG_UNUSED(buf);

	*evt = net_buf_alloc(&long_rsp_pool, K_FOREVER);
	net_buf_add_u8(*evt, BT_HCI_H4_EVT);
	evt_create(*evt, BT_HCI_EVT_CMD_COMPLETE, sizeof(*cc) + len);
	cc = net_buf_add(*evt, sizeof(*cc));
	cc->ncmd = 1U;
	cc->opcode = sys_cpu_to_le16(opcode);

	rp = net_buf_add(*evt, len);
	(void)memset(rp, 0xAA, len);
	rp->status = BT_HCI_ERR_SUCCESS;
}

static const struct cmd_handler cmds[] = {
	{
		TEST_OP_LONG_RSP,
		LONG_RSP_SIZE,
		long_rsp,
	},
	{
		BT_HCI_OP_READ_LOCAL_FEATURES,
		sizeof(struct bt_hci_rp_read_local_features),
		read_local_features,
	},
	{
		BT_HCI_OP_READ_SUPPORTED_COMMANDS,
		sizeof(struct bt_hci_rp_read_supported_commands),
		read_supported_commands,
	},
	{
		BT_HCI_OP_READ_BD_ADDR,
		sizeof(struct bt_hci_rp_read_bd_addr),
		read_bd_addr,
	},
	{
		BT_HCI_OP_LE_READ_LOCAL_FEATURES,
		sizeof(struct bt_hci_rp_le_read_local_features),
		le_read_local_features,
	},
	{
		BT_HCI_OP_LE_READ_BUFFER_SIZE,
		sizeof(struct bt_hci_rp_le_read_buffer_size),
		le_read_buffer_size,
	},
	{
		BT_HCI_OP_LE_READ_SUPP_STATES,
		sizeof(struct bt_hci_rp_le_read_supp_states),
		le_read_supp_states,
	},
};

/* What the test looks at: how often the controller has been reset, how often
 * it has been told to disconnect, how many data packets it has been given, and
 * what the driver's close() is to return. A silent controller drops every
 * command, and a controller that stops goes silent once it has answered a
 * command. A driver that blocks stays in send() for longer than the command
 * timeout.
 */
static unsigned int reset_count;
static unsigned int disconnect_count;
static unsigned int data_count;
static unsigned int cmd_count;
static unsigned int close_count;
static int close_err;
static bool silent;
static bool stops;
static bool blocks;

/* The driver reports its controller gone in the middle of sending a command */
static bool lost_in_send;

/* What send() returns for that command */
static int lost_in_send_err;

/* The driver reports its controller gone in the middle of opening the transport */
static bool lost_in_open;

/* What the driver's open() is to return */
static int open_err;

/* What close_count was when open() returned */
static unsigned int open_close_count;

static K_SEM_DEFINE(available_sem, 0, 1);

/* The driver reports its controller available in the middle of a close */
static bool available_in_close;

/* Whether the application was told while the close went on */
static bool available_told_in_close;

/* What the driver's send() is to return for a data packet */
static int data_err;
static int cmd_send_err;

/* Whether the driver's close() was called while it was sending the slow
 * command, and what the driver gives once it is done sending it.
 */
static bool closed_in_send;
static K_SEM_DEFINE(slow_send_done, 0, 1);

/* Given for every data packet that the driver's send() is handed */
static K_SEM_DEFINE(data_sem, 0, K_SEM_MAX_LIMIT);

/* How long the controller takes to respond to a reset, as one at the other end
 * of a UART or USB link does.
 */
static k_timeout_t reset_rsp_delay;

/* The status that the controller responds to a reset with */
static uint8_t reset_status;

static void reset_rsp_handler(struct k_work *work)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct net_buf *evt = NULL;

	ARG_UNUSED(work);

	generic_success(NULL, &evt, GENERIC_RP_SIZE, BT_HCI_OP_RESET);
	bt_hci_recv(dev, evt);
}

static K_WORK_DELAYABLE_DEFINE(reset_rsp_work, reset_rsp_handler);

/* How long the controller takes to respond to a disconnect command, what it
 * responds with, and the connection that the command was for. The controller
 * can also report that connection as disconnected while the transport is being
 * closed, as one that has not been reset does.
 */
static k_timeout_t disconnect_rsp_delay;
static uint8_t disconnect_status;
static uint16_t disconnect_handle;
static bool disconnect_at_close;

/* The controller delivers an advertising report when the transport is opened,
 * as one that open() does not reset does while it goes on scanning.
 */
static bool adv_report_at_open;

/* The same with an inquiry result, for a controller that goes on with an inquiry */
static bool inquiry_result_at_open;

/* Whether the transport was still open when the disconnect command arrived */
static bool disconnect_before_close;

static void disconn_complete_recv(const struct device *dev)
{
	struct bt_hci_evt_disconn_complete *complete;
	struct net_buf *evt;

	evt = bt_buf_get_evt(BT_HCI_EVT_DISCONN_COMPLETE, false, K_FOREVER);
	evt_create(evt, BT_HCI_EVT_DISCONN_COMPLETE, sizeof(*complete));
	complete = net_buf_add(evt, sizeof(*complete));
	complete->status = BT_HCI_ERR_SUCCESS;
	complete->handle = disconnect_handle;
	complete->reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;
	bt_hci_recv(dev, evt);
}

/* The controller accepts the command and the connection is gone, unless it is
 * to reject the command.
 */
static void disconnect_rsp_handler(struct k_work *work)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));

	ARG_UNUSED(work);

	bt_hci_recv(dev, cmd_status(disconnect_status, BT_HCI_OP_DISCONNECT));

	if (disconnect_status != BT_HCI_ERR_SUCCESS) {
		return;
	}

	disconn_complete_recv(dev);
}

static K_WORK_DELAYABLE_DEFINE(disconnect_rsp_work, disconnect_rsp_handler);

/* The Host Number Of Completed Packets commands that the controller has been
 * given: how many, and the first entry of each of the first few of them.
 */
#define HOST_NCP_LOG_SIZE 4U

struct host_ncp {
	uint8_t num_handles;
	uint16_t handle;
	uint16_t count;
};

static struct host_ncp host_ncp_log[HOST_NCP_LOG_SIZE];
static atomic_t host_ncp_num;
static K_SEM_DEFINE(host_ncp_sem, 0, K_SEM_MAX_LIMIT);

static void host_ncp_handle(const struct net_buf *cmd)
{
	const struct bt_hci_cp_host_num_completed_packets *cp = (const void *)cmd->data;
	atomic_val_t num = atomic_inc(&host_ncp_num);

	if (num < HOST_NCP_LOG_SIZE) {
		host_ncp_log[num].num_handles = cp->num_handles;
		host_ncp_log[num].handle = sys_le16_to_cpu(cp->h[0].handle);
		host_ncp_log[num].count = sys_le16_to_cpu(cp->h[0].count);
	}

	k_sem_give(&host_ncp_sem);
}

/* How often the controller has been asked to update the connection
 * parameters. It takes its time to accept an update.
 */
static unsigned int conn_update_count;

static void conn_update_rsp_handler(struct k_work *work)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));

	ARG_UNUSED(work);

	bt_hci_recv(dev, cmd_status(BT_HCI_ERR_SUCCESS, BT_HCI_OP_LE_CONN_UPDATE));
}

static K_WORK_DELAYABLE_DEFINE(conn_update_rsp_work, conn_update_rsp_handler);

/* The peer supports the Connection Parameters Request procedure, as the
 * controller does, so the Host updates the connection parameters with a
 * command.
 */
static void remote_features_rsp(const struct device *dev, const struct net_buf *cmd)
{
	const struct bt_hci_cp_le_read_remote_features *cp = (const void *)cmd->data;
	struct bt_hci_evt_le_remote_feat_complete *complete;
	struct bt_hci_evt_le_meta_event *meta;
	struct net_buf *evt;

	bt_hci_recv(dev, cmd_status(BT_HCI_ERR_SUCCESS, BT_HCI_OP_LE_READ_REMOTE_FEATURES));

	evt = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	evt_create(evt, BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + sizeof(*complete));
	meta = net_buf_add(evt, sizeof(*meta));
	meta->subevent = BT_HCI_EVT_LE_REMOTE_FEAT_COMPLETE;
	complete = net_buf_add(evt, sizeof(*complete));
	(void)memset(complete, 0, sizeof(*complete));
	complete->status = BT_HCI_ERR_SUCCESS;
	complete->handle = cp->handle;
	complete->features[0] = BIT(BT_LE_FEAT_BIT_CONN_PARAM_REQ);
	bt_hci_recv(dev, evt);
}

static void cmd_handle(const struct device *dev, struct net_buf *cmd)
{
	struct net_buf *evt = NULL;
	struct bt_hci_cmd_hdr *chdr;
	uint16_t opcode;

	chdr = net_buf_pull_mem(cmd, sizeof(*chdr));
	opcode = sys_le16_to_cpu(chdr->opcode);

	if (opcode == BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS) {
		/* The controller does not respond to this command */
		host_ncp_handle(cmd);
		return;
	}

	if (opcode == BT_HCI_OP_DISCONNECT) {
		const struct bt_hci_cp_disconnect *cp = (const void *)cmd->data;

		disconnect_count++;
		disconnect_handle = cp->handle;
		disconnect_before_close = (close_count == 0U);

		/* K_FOREVER: the response does not make it before the transport
		 * is closed, after which the driver delivers nothing.
		 */
		if (!K_TIMEOUT_EQ(disconnect_rsp_delay, K_FOREVER)) {
			(void)k_work_schedule(&disconnect_rsp_work, disconnect_rsp_delay);
		}

		return;
	}

	if (opcode == BT_HCI_OP_LE_READ_REMOTE_FEATURES) {
		remote_features_rsp(dev, cmd);
		return;
	}

	if (opcode == BT_HCI_OP_LE_CONN_UPDATE) {
		conn_update_count++;
		/* The update must still be waiting for this answer when
		 * bt_disable() takes the connection down. If the answer came at
		 * once, the update would be over by then and the test would not
		 * show the bug. bt_disable() closes the transport before any
		 * simulated time passes, and the close drops the answer, so a
		 * delay of any length keeps the update waiting.
		 */
		(void)k_work_schedule(&conn_update_rsp_work, K_MSEC(10));
		return;
	}

	if (opcode == BT_HCI_OP_RESET) {
		reset_count++;

		if (reset_status != BT_HCI_ERR_SUCCESS) {
			struct bt_hci_evt_cc_status *rp;

			rp = cmd_complete(&evt, sizeof(*rp), opcode);
			rp->status = reset_status;
			bt_hci_recv(dev, evt);
			return;
		}

		if (!K_TIMEOUT_EQ(reset_rsp_delay, K_NO_WAIT)) {
			(void)k_work_schedule(&reset_rsp_work, reset_rsp_delay);
			return;
		}
	}

	for (size_t i = 0U; i < ARRAY_SIZE(cmds); i++) {
		if (cmds[i].opcode == opcode) {
			cmds[i].handler(cmd, &evt, cmds[i].len, opcode);
			bt_hci_recv(dev, evt);
			return;
		}
	}

	generic_success(cmd, &evt, GENERIC_RP_SIZE, opcode);
	bt_hci_recv(dev, evt);
}

static void adv_report_recv(const struct device *dev)
{
	struct bt_hci_evt_le_advertising_info *info;
	struct bt_hci_evt_le_meta_event *meta;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + 2U + sizeof(*info));
	meta = net_buf_add(buf, sizeof(*meta));
	meta->subevent = BT_HCI_EVT_LE_ADVERTISING_REPORT;
	net_buf_add_u8(buf, 1U);
	info = net_buf_add(buf, sizeof(*info));
	(void)memset(info, 0, sizeof(*info));
	info->evt_type = BT_GAP_ADV_TYPE_ADV_NONCONN_IND;
	info->addr.type = BT_ADDR_LE_RANDOM;
	net_buf_add_u8(buf, 0U);
	bt_hci_recv(dev, buf);
}

static void inquiry_result_recv(const struct device *dev)
{
	struct bt_hci_evt_inquiry_result_with_rssi *result;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_INQUIRY_RESULT_WITH_RSSI, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_INQUIRY_RESULT_WITH_RSSI, 1U + sizeof(*result));
	net_buf_add_u8(buf, 1U);
	result = net_buf_add(buf, sizeof(*result));
	(void)memset(result, 0, sizeof(*result));
	bt_hci_recv(dev, buf);
}

/* With CONFIG_BT_WAIT_NOP, the Host sends the first command only after the
 * controller has given it a command credit. This fake controller does so
 * with a Command Complete event with the opcode BT_OP_NOP, except when it is
 * silent.
 */
static int driver_open(const struct device *dev)
{
	if (IS_ENABLED(CONFIG_BT_WAIT_NOP) && !silent) {
		struct net_buf *evt;

		(void)cmd_complete(&evt, 0U, BT_OP_NOP);
		bt_hci_recv(dev, evt);
	}

	if (adv_report_at_open) {
		adv_report_recv(dev);
	}

	if (inquiry_result_at_open) {
		inquiry_result_recv(dev);
	}

	if (IS_ENABLED(CONFIG_TEST_DRIVER_STATE_REPORT) && lost_in_open) {
		lost_in_open = false;
		cmd_send_err = -EIO;
		bt_hci_report_unavailable(dev);

		/* As an open that waits for the controller gets to do. The
		 * Host must not close the transport in the meantime.
		 */
		k_sleep(K_MSEC(10));
		open_close_count = close_count;
	}

	return open_err;
}

static __maybe_unused int driver_close(const struct device *dev)
{
	close_count++;

	/* A response that has not been delivered is lost with the transport */
	(void)k_work_cancel_delayable(&conn_update_rsp_work);

	if (disconnect_at_close) {
		disconn_complete_recv(dev);
	}

	if (IS_ENABLED(CONFIG_TEST_DRIVER_STATE_REPORT) && available_in_close) {
		available_in_close = false;
		bt_hci_report_available(dev);

		k_sleep(K_MSEC(10));
		available_told_in_close = k_sem_count_get(&available_sem) != 0U;
	}

	return close_err;
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	uint8_t type = net_buf_pull_u8(buf);

	if (type == BT_HCI_H4_CMD) {
		cmd_count++;
	}

	if (type != BT_HCI_H4_CMD) {
		data_count++;
		k_sem_give(&data_sem);

		if (data_err != 0) {
			/* The buffer stays with the caller */
			return data_err;
		}
	} else if (cmd_send_err != 0) {
		/* The buffer stays with the caller */
		return cmd_send_err;
	} else if (IS_ENABLED(CONFIG_TEST_DRIVER_STATE_REPORT) && lost_in_send) {
		lost_in_send = false;
		cmd_send_err = -EIO;
		bt_hci_report_unavailable(dev);

		if (lost_in_send_err != 0) {
			return lost_in_send_err;
		}
	} else if (blocks) {
		/* The command timeout of the Host is 10 s. */
		k_sleep(K_SECONDS(15));
	} else if (!silent) {
		if (sys_get_le16(buf->data) == TEST_OP_SLOW_SEND) {
			unsigned int closes = close_count;

			(void)k_sleep(SLOW_SEND_TIME);
			closed_in_send = (close_count != closes);
			k_sem_give(&slow_send_done);
		}

		cmd_handle(dev, buf);
		silent = stops;
	}
	net_buf_unref(buf);

	return 0;
}

static DEVICE_API(bt_hci, driver_api) = {
	.open = driver_open,
#if !defined(CONFIG_TEST_DRIVER_NO_CLOSE)
	.close = driver_close,
#endif
	.send = driver_send,
};

#define TEST_DEVICE_INIT(inst)                                                                     \
	static struct bt_hci_driver_data driver_data_##inst = {0};                                 \
	static const struct bt_hci_driver_config driver_config_##inst =                            \
		BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst);                                            \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &driver_data_##inst, &driver_config_##inst,        \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api)

DT_INST_FOREACH_STATUS_OKAY(TEST_DEVICE_INIT)

static K_THREAD_STACK_DEFINE(disable_stack, CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread disable_thread;
/* The result of bt_disable() in disable_thread. The value is -EINPROGRESS from
 * the creation of the thread until bt_disable() returns.
 */
static int disable_err;

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* The Host asserts in the tests where the controller stops or the
	 * driver blocks, which leaves it in the middle of bt_enable(), so each
	 * of those tests runs alone. So does the test with bt_disable() on the
	 * system workqueue, whose configuration is there only for it.
	 */
	if (IS_ENABLED(CONFIG_TEST_CTLR_STOPS) || IS_ENABLED(CONFIG_TEST_SEND_BLOCKS) ||
	    IS_ENABLED(CONFIG_TEST_DISABLE_ON_SYSWQ)) {
		ztest_test_skip();
	}

	/* Not ready before the settings are loaded, which has its own suite */
	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		ztest_test_skip();
	}

	close_err = 0;
	silent = false;
	data_err = 0;
	cmd_send_err = 0;
	lost_in_send = false;
	lost_in_send_err = 0;
	lost_in_open = false;
	open_err = 0;
	available_in_close = false;
	reset_rsp_delay = K_NO_WAIT;
	reset_status = BT_HCI_ERR_SUCCESS;
	disconnect_rsp_delay = K_NO_WAIT;
	disconnect_status = BT_HCI_ERR_SUCCESS;
	disconnect_at_close = false;
	adv_report_at_open = false;
	inquiry_result_at_open = false;
	if (!bt_is_ready()) {
		zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	}

	reset_count = 0U;
	disconnect_count = 0U;
	data_count = 0U;
	k_sem_reset(&data_sem);
	cmd_count = 0U;
	close_count = 0U;
}

/* A test can fail while disable_thread is still in bt_disable(). Stop the
 * thread in that case, so that it does not run during the tests that follow.
 */
static void bt_disable_after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* k_thread_abort() is called only for a thread that was created. On
	 * native_sim it crashes for a thread that was never created, as it reads
	 * arch data that only k_thread_create() sets.
	 */
	if (disable_err == -EINPROGRESS) {
		k_thread_abort(&disable_thread);
		disable_err = 0;
	}
}

ZTEST_SUITE(bt_disable, NULL, NULL, before, bt_disable_after, NULL);

/* The response to a command is handed to the sender in the command's own
 * buffer, which is as large as the events that the Host is configured to
 * receive. A longer response must fail the command instead of being written
 * past that buffer, and the commands that follow must work.
 */
static ZTEST(bt_disable, test_command_response_too_long)
{
	struct bt_hci_rp_read_bd_addr *rp;
	struct net_buf *rsp = NULL;
	int err;

	/* The commands of extended advertising and of BR/EDR make the buffers long enough */
	if (IS_ENABLED(CONFIG_BT_EXT_ADV) || IS_ENABLED(CONFIG_BT_CLASSIC)) {
		ztest_test_skip();
	}

	err = bt_hci_cmd_send_sync(TEST_OP_LONG_RSP, NULL, &rsp);
	zassert_equal(err, -EIO, "Unexpected result %d for a response that is too long", err);
	zassert_is_null(rsp, "A response was handed over");

	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_BD_ADDR, NULL, &rsp);
	zassert_ok(err, "The next command failed (err %d)", err);
	zassert_equal(rsp->len, sizeof(*rp), "Unexpected response length %u", rsp->len);
	rp = (void *)rsp->data;
	zassert_equal(rp->bdaddr.val[0], 0x11, "Unexpected response contents");
	net_buf_unref(rsp);
}

/* A driver without a close() op cannot be disabled, and bt_disable() has to
 * find that out before it tears anything down: the controller must not have
 * been reset under a Host that goes on saying it is ready.
 */
static ZTEST(bt_disable, test_driver_without_close_op)
{
	int err;

	if (!IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	err = bt_disable();
	zassert_equal(err, -ENOSYS, "bt_disable() gave %d (!= %d)", err, -ENOSYS);
	zassert_equal(reset_count, 0U, "The controller was reset %u times", reset_count);
	zassert_true(bt_is_ready(), "Bluetooth is no longer ready");
}

/* When the driver fails to close its transport the controller has already
 * been reset and the connections are gone, so the Host must not claim to be
 * ready again. The disable can be retried, after which Bluetooth can be
 * enabled again.
 */
static ZTEST(bt_disable, test_close_failure)
{
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	close_err = -EIO;
	err = bt_disable();
	zassert_equal(err, -EIO, "bt_disable() gave %d (!= %d)", err, -EIO);
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);
	zassert_equal(reset_count, 1U, "The controller was reset %u times", reset_count);
	zassert_false(bt_is_ready(), "Bluetooth claims to be ready after a failed disable");

	close_err = 0;
	zassert_ok(bt_disable(), "Retrying the disable failed");
	zassert_false(bt_is_ready(), "Bluetooth is ready after a disable");

	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

/* bt_disable() with a controller that cannot be reset closes the transport and
 * says so.
 */
static void disable_reset_fails(void)
{
	int err = bt_disable();

	zassert_equal(err, -EHOSTDOWN, "bt_disable() gave %d (!= %d)", err, -EHOSTDOWN);
}

/* A controller that fails the reset does not keep Bluetooth from being
 * disabled: the Host has torn down its advertising sets by then, so it goes on
 * and closes the transport instead of claiming to be ready again. The caller is
 * told, as the controller may go on advertising, and bt_enable() resets the
 * controller once more.
 */
static ZTEST(bt_disable, test_reset_failure)
{
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	if (IS_ENABLED(CONFIG_BT_BROADCASTER)) {
		zassert_ok(bt_le_adv_start(BT_LE_ADV_NCONN, NULL, 0U, NULL, 0U),
			   "Advertising failed to start");
	}

	reset_status = BT_HCI_ERR_HW_FAILURE;
	disable_reset_fails();
	zassert_equal(reset_count, 1U, "The controller was reset %u times", reset_count);
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);
	zassert_false(bt_is_ready(), "Bluetooth is ready after a disable");

	err = bt_disable();
	zassert_equal(err, -EALREADY, "bt_disable() gave %d (!= %d)", err, -EALREADY);

	reset_status = BT_HCI_ERR_SUCCESS;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_equal(reset_count, 2U, "The controller was reset %u times", reset_count);
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

/* A driver that has lost its controller can fail every command. The reset then
 * fails without reaching the controller, and that ends as when the controller
 * fails it.
 */
static ZTEST(bt_disable, test_reset_send_failure)
{
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	cmd_send_err = -EIO;

	if (IS_ENABLED(CONFIG_BT_BROADCASTER)) {
		err = bt_le_adv_start(BT_LE_ADV_NCONN, NULL, 0U, NULL, 0U);
		zassert_equal(err, -EIO, "A command that cannot be sent gave %d (!= %d)", err,
			      -EIO);
	}

	disable_reset_fails();
	zassert_equal(reset_count, 0U, "The controller was reset %u times", reset_count);
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);
	zassert_false(bt_is_ready(), "Bluetooth is ready after a disable");

	cmd_send_err = 0;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_equal(reset_count, 1U, "The controller was reset %u times", reset_count);
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

/* A failed close goes before a failed reset: Bluetooth is not disabled yet, and
 * the disable can be tried again.
 */
static ZTEST(bt_disable, test_reset_failure_close_failure)
{
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	reset_status = BT_HCI_ERR_HW_FAILURE;
	close_err = -EIO;
	err = bt_disable();
	zassert_equal(err, -EIO, "bt_disable() gave %d (!= %d)", err, -EIO);
	zassert_false(bt_is_ready(), "Bluetooth is ready after a failed disable");

	close_err = 0;
	disable_reset_fails();
	zassert_equal(reset_count, 2U, "The controller was reset %u times", reset_count);
	zassert_equal(close_count, 2U, "close() was called %u times", close_count);

	reset_status = BT_HCI_ERR_SUCCESS;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

/* A controller that fails the reset when Bluetooth is enabled leaves the
 * transport open. bt_disable() closes it although the controller fails the
 * reset again, so that the enable can be tried once more.
 */
static ZTEST(bt_disable, test_enable_reset_failure)
{
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	zassert_ok(bt_disable(), "Bluetooth disable failed");

	reset_status = BT_HCI_ERR_HW_FAILURE;
	err = bt_enable(NULL);
	zassert_equal(err, -EIO, "bt_enable() gave %d (!= %d)", err, -EIO);
	zassert_false(bt_is_ready(), "Bluetooth is ready after a failed init");

	disable_reset_fails();
	zassert_equal(close_count, 2U, "close() was called %u times", close_count);

	reset_status = BT_HCI_ERR_SUCCESS;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

#if defined(CONFIG_BT_OBSERVER)
static atomic_t scan_report_count;

static void scan_report(const bt_addr_le_t *addr, int8_t rssi, uint8_t adv_type,
			struct net_buf_simple *buf)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(rssi);
	ARG_UNUSED(adv_type);
	ARG_UNUSED(buf);

	atomic_inc(&scan_report_count);
}

/* A controller that could not be reset goes on scanning, and if open() does not
 * reset it either it delivers a report before bt_enable() does. The scan that
 * the report belongs to ended with the disable, and its callback must not run.
 */
static ZTEST(bt_disable, test_scan_report_after_reset_failure)
{
	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, scan_report), "Scanning failed to start");
	atomic_clear(&scan_report_count);

	reset_status = BT_HCI_ERR_HW_FAILURE;
	disable_reset_fails();

	/* The Host goes on to process the report during the reset */
	reset_status = BT_HCI_ERR_SUCCESS;
	reset_rsp_delay = K_MSEC(20);
	adv_report_at_open = true;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");

	zassert_equal(atomic_get(&scan_report_count), 0, "The scan callback ran %ld times",
		      (long)atomic_get(&scan_report_count));
}
#endif /* CONFIG_BT_OBSERVER */

#if defined(CONFIG_BT_CLASSIC)
/* A controller that could not be reset goes on with an inquiry. The memory for
 * the results belongs to the application again once Bluetooth is disabled, so
 * the Host must not write a result to it that arrives before the next reset.
 */
static ZTEST(bt_disable, test_inquiry_result_after_reset_failure)
{
	static struct bt_br_discovery_result results[1];
	static struct bt_br_discovery_result released[1];
	const struct bt_br_discovery_param param = {
		.length = 0x30U,
	};

	zassert_ok(bt_br_discovery_start(&param, results, ARRAY_SIZE(results)),
		   "Discovery failed to start");

	reset_status = BT_HCI_ERR_HW_FAILURE;
	disable_reset_fails();
	(void)memset(results, 0xAA, sizeof(results));
	(void)memset(released, 0xAA, sizeof(released));

	/* The Host goes on to process the result during the reset */
	reset_status = BT_HCI_ERR_SUCCESS;
	reset_rsp_delay = K_MSEC(20);
	inquiry_result_at_open = true;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");

	zassert_mem_equal(results, released, sizeof(results), "The Host wrote a result");
}
#endif /* CONFIG_BT_CLASSIC */

static ZTEST(bt_disable, test_enable_disable_cycle)
{
	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);
	zassert_false(bt_is_ready(), "Bluetooth is ready after a disable");

	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

static void disable_entry(void *p1, void *p2, void *p3)
{
	int *err = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	*err = bt_disable();
}

/* Call bt_disable() in disable_thread, at priority @p prio */
static void disable_in_thread(int prio)
{
	disable_err = -EINPROGRESS;
	(void)k_thread_create(&disable_thread, disable_stack, K_THREAD_STACK_SIZEOF(disable_stack),
			      disable_entry, &disable_err, NULL, NULL, prio, 0, K_NO_WAIT);
}

/* A command that the application sends while bt_disable() waits for the reset
 * is transmitted once the controller has responded to the reset, by a driver
 * that takes its time in send(). bt_disable() must not close the transport
 * before send() has returned: the driver could otherwise still be sending the
 * command during the close, or after the next bt_enable(). The command is
 * then completed by its response, which comes before the close.
 */
static ZTEST(bt_disable, test_close_after_send)
{
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	k_sem_reset(&slow_send_done);
	reset_rsp_delay = K_MSEC(20);

	/* Below the priority of the TX processor, so that the TX processor
	 * takes the command on once the controller has responded to the reset,
	 * before bt_disable() goes on.
	 */
	disable_in_thread(K_PRIO_PREEMPT(1));

	(void)k_sleep(K_MSEC(10));
	err = bt_hci_cmd_send_sync(TEST_OP_SLOW_SEND, NULL, NULL);

	zassert_ok(k_thread_join(&disable_thread, K_SECONDS(1)), "bt_disable() did not return");
	zassert_ok(k_sem_take(&slow_send_done, K_SECONDS(1)), "The command was not sent");
	zassert_ok(disable_err, "Bluetooth disable failed (err %d)", disable_err);
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);
	zassert_false(closed_in_send, "The transport was closed during a send");
	zassert_ok(err, "The command failed (err %d)", err);

	reset_rsp_delay = K_NO_WAIT;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

/* A controller that never responds makes bt_enable() fail, instead of the
 * Host asserting on the timeout of its first command. The transport is closed
 * again, so Bluetooth can be enabled once the controller responds.
 */
static ZTEST(bt_disable, test_enable_silent_controller)
{
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	zassert_ok(bt_disable(), "Bluetooth disable failed");

	silent = true;
	err = bt_enable(NULL);
	zassert_equal(err, -ETIMEDOUT, "bt_enable() gave %d (!= %d)", err, -ETIMEDOUT);
	zassert_equal(close_count, 2U, "close() was called %u times", close_count);
	zassert_false(bt_is_ready(), "Bluetooth is ready without a controller");

	silent = false;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a silent controller failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

static K_SEM_DEFINE(ready_sem, 0, 1);
static int ready_err;

static void ready_cb(int err)
{
	ready_err = err;
	k_sem_give(&ready_sem);
}

/* As above, with the initialization and the close of the transport done on
 * the system work queue.
 */
static ZTEST(bt_disable, test_enable_silent_controller_cb)
{
	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	zassert_ok(bt_disable(), "Bluetooth disable failed");

	silent = true;
	zassert_ok(bt_enable(ready_cb), "bt_enable() failed");
	zassert_ok(k_sem_take(&ready_sem, K_SECONDS(30)), "The ready callback was not called");
	zassert_equal(ready_err, -ETIMEDOUT, "The ready callback gave %d (!= %d)", ready_err,
		      -ETIMEDOUT);
	zassert_equal(close_count, 2U, "close() was called %u times", close_count);
	zassert_false(bt_is_ready(), "Bluetooth is ready without a controller");

	silent = false;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a silent controller failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

static K_THREAD_STACK_DEFINE(enable_stack, CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread enable_thread;
static bool enable_returned;

static void enable_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ztest_set_fault_valid(true);
	(void)bt_enable(NULL);
	enable_returned = true;
}

/* Call bt_enable() in a thread of its own, which the assert aborts, and check
 * that the Host asserted without closing the transport.
 */
static void enable_until_assert(void)
{
	k_thread_create(&enable_thread, enable_stack, K_THREAD_STACK_SIZEOF(enable_stack),
			enable_entry, NULL, NULL, NULL, CONFIG_ZTEST_THREAD_PRIORITY, 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&enable_thread, K_FOREVER), "Joining the enable thread failed");

	zassert_false(enable_returned, "bt_enable() returned instead of asserting");
	zassert_equal(close_count, 0U, "close() was called %u times", close_count);
}

/* A controller that answers HCI Reset and then stops responding is there but
 * broken, so the Host asserts on the timeout instead of failing bt_enable().
 */
static ZTEST(bt_ctlr_stops, test_enable_ctlr_stops)
{
	if (!IS_ENABLED(CONFIG_TEST_CTLR_STOPS)) {
		ztest_test_skip();
	}

	stops = true;
	enable_until_assert();
	zassert_equal(reset_count, 1U, "The controller was reset %u times", reset_count);
}

ZTEST_SUITE(bt_ctlr_stops, NULL, NULL, NULL, NULL, NULL);

/* The transport must not be closed while the driver is in send(), so when the
 * command times out during a send, the Host asserts instead of failing
 * bt_enable().
 */
static ZTEST(bt_send_blocks, test_enable_send_blocks)
{
	if (!IS_ENABLED(CONFIG_TEST_SEND_BLOCKS)) {
		ztest_test_skip();
	}

	blocks = true;
	enable_until_assert();
}

ZTEST_SUITE(bt_send_blocks, NULL, NULL, NULL, NULL, NULL);

#if defined(CONFIG_BT_PERIPHERAL) && defined(CONFIG_BT_GATT_CLIENT)
#define TEST_CONN_HANDLE 0x0001U

static K_SEM_DEFINE(connected_sem, 0, 1);
static K_SEM_DEFINE(disconnected_sem, 0, 1);
static unsigned int disconnected_count;
static struct bt_conn *test_conn;

static void connected(struct bt_conn *conn, uint8_t err)
{
	zassert_equal(err, 0U, "Connection failed (0x%02x)", err);

	test_conn = bt_conn_ref(conn);
	k_sem_give(&connected_sem);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(reason);

	disconnected_count++;
	k_sem_give(&disconnected_sem);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

/* The controller reports a connection to its advertiser or, with an error
 * status, the end of its directed advertising.
 */
static void conn_complete_recv(uint8_t status)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	const bt_addr_le_t peer = {
		.type = BT_ADDR_LE_RANDOM,
		.a.val = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0xc6U},
	};
	struct bt_hci_evt_le_conn_complete *evt;
	struct bt_hci_evt_le_meta_event *meta;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + sizeof(*evt));
	meta = net_buf_add(buf, sizeof(*meta));
	meta->subevent = BT_HCI_EVT_LE_CONN_COMPLETE;
	evt = net_buf_add(buf, sizeof(*evt));
	(void)memset(evt, 0, sizeof(*evt));
	evt->status = status;
	evt->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	evt->role = BT_HCI_ROLE_PERIPHERAL;
	bt_addr_le_copy(&evt->peer_addr, &peer);
	evt->interval = sys_cpu_to_le16(BT_GAP_INIT_CONN_INT_MIN);
	evt->supv_timeout = sys_cpu_to_le16(BT_GAP_MS_TO_CONN_TIMEOUT(4000U));
	bt_hci_recv(dev, buf);
}

static void connect_as_peripheral(void)
{
	zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U),
		   "Advertising failed to start");

	conn_complete_recv(BT_HCI_ERR_SUCCESS);

	zassert_ok(k_sem_take(&connected_sem, K_SECONDS(1)), "No connection");
}

static void mtu_exchanged(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(err);
	ARG_UNUSED(params);
}

/* Whether the request was sent while bt_disable() was waiting for the reset */
static bool sent_during_reset;

static void send_handler(struct k_work *work)
{
	static struct bt_gatt_exchange_params params = {
		.func = mtu_exchanged,
	};

	bool before;

	ARG_UNUSED(work);

	before = !bt_is_ready() && k_work_delayable_is_pending(&reset_rsp_work);

	zassert_ok(bt_gatt_exchange_mtu(test_conn, &params), "Failed to queue a request");

	sent_during_reset =
		before && !bt_is_ready() && k_work_delayable_is_pending(&reset_rsp_work);
}

static K_WORK_DELAYABLE_DEFINE(send_work, send_handler);

/* An application that keeps sending while bt_disable() waits for the controller
 * to be reset has its data held back, the Host being no longer ready. Nothing
 * of it may reach the controller, and the Host must not disconnect the
 * connection, which bt_disable() is about to take down anyway: the command
 * would be issued by the thread that transmits commands, which cannot wait for
 * one of its own.
 */
static ZTEST(bt_disable, test_data_sent_during_disable)
{
	int64_t start;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	connect_as_peripheral();

	sent_during_reset = false;
	reset_rsp_delay = K_MSEC(20);
	(void)k_work_schedule(&send_work, K_MSEC(10));

	start = k_uptime_get();
	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_true(k_uptime_get() - start < MSEC_PER_SEC, "bt_disable() took %lld ms",
		     k_uptime_get() - start);

	zassert_true(sent_during_reset, "The request was not sent during the reset");
	zassert_equal(disconnect_count, 0U, "The controller was told to disconnect %u times",
		      disconnect_count);
	zassert_equal(data_count, 0U, "The controller was given %u data packets", data_count);

	bt_conn_drop(&test_conn);

	/* The connection that was taken down with data queued for it has been
	 * let go of, so that a new one can be had.
	 */
	reset_rsp_delay = K_NO_WAIT;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	connect_as_peripheral();

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_drop(&test_conn);
}

/* An application thread sends the HCI Disconnect command itself and waits
 * for the response, as the Host does with most of its commands; a request
 * through bt_conn_disconnect() does not wait. A separate thread is used
 * because the system workqueue delivers the delayed controller responses in
 * this test, so it must not be blocked waiting for one.
 */
static K_THREAD_STACK_DEFINE(app_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_work_q app_workq;
static K_SEM_DEFINE(disconnect_returned, 0, 1);
static int disconnect_err;
static int64_t disconnect_return_time;

static void disconnect_handler(struct k_work *work)
{
	struct bt_hci_cp_disconnect *cp;
	struct net_buf *buf;

	ARG_UNUSED(work);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	cp->reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;

	disconnect_err = bt_hci_cmd_send_sync(BT_HCI_OP_DISCONNECT, buf, NULL);
	disconnect_return_time = k_uptime_get();
	k_sem_give(&disconnect_returned);
}

static K_WORK_DELAYABLE_DEFINE(disconnect_work, disconnect_handler);

/* A command that another thread sends while bt_disable() waits for the reset is
 * transmitted once the controller has responded to the reset, and is on its way
 * when bt_disable() closes the transport. Its sender must be told that it
 * failed, there and then: the response that it waits for cannot come.
 */
static ZTEST(bt_disable, test_command_in_flight_at_close)
{
	static bool started;
	int64_t start;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	if (!started) {
		k_work_queue_init(&app_workq);
		k_work_queue_start(&app_workq, app_stack, K_THREAD_STACK_SIZEOF(app_stack),
				   K_PRIO_PREEMPT(1), NULL);
		started = true;
	}

	connect_as_peripheral();

	reset_rsp_delay = K_MSEC(20);
	disconnect_rsp_delay = K_FOREVER;
	disconnect_before_close = false;
	k_sem_reset(&disconnect_returned);
	(void)k_work_schedule_for_queue(&app_workq, &disconnect_work, K_MSEC(10));

	start = k_uptime_get();
	zassert_ok(bt_disable(), "Bluetooth disable failed");

	zassert_equal(disconnect_count, 1U, "The controller got %u disconnect commands",
		      disconnect_count);
	zassert_true(disconnect_before_close,
		     "The disconnect command was sent after the transport was closed");

	zassert_ok(k_sem_take(&disconnect_returned, K_SECONDS(1)),
		   "The sender of the command did not return");
	zassert_true(disconnect_return_time - start < MSEC_PER_SEC,
		     "The sender of the command returned after %lld ms",
		     disconnect_return_time - start);
	zassert_equal(disconnect_err, -EHOSTDOWN, "The command gave %d (!= %d)", disconnect_err,
		      -EHOSTDOWN);

	bt_conn_drop(&test_conn);

	/* Bluetooth comes up again and connects */
	reset_rsp_delay = K_NO_WAIT;
	disconnect_rsp_delay = K_NO_WAIT;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	connect_as_peripheral();

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_drop(&test_conn);
}

/* A thread priority above the Bluetooth workqueue */
#define ABOVE_BT_WORKQ_PRIO K_PRIO_COOP(CONFIG_BT_RX_PRIO - 1)

/* How long the tests below wait for bt_disable() to return and for the
 * disconnected callback. Both happen before any simulated time passes, so a
 * wait of any length is enough when the Host works, and a wait of one second
 * ends a failing test soon.
 */
#define DISABLE_TIMEOUT K_SECONDS(1)

static void count_conn(struct bt_conn *conn, void *user_data)
{
	unsigned int *count = user_data;

	ARG_UNUSED(conn);

	(*count)++;
}

/* The disconnected callback has run once, and the connection object is let go
 * of when the test drops its reference.
 */
static void expect_conn_released(void)
{
	unsigned int count = 0U;

	zassert_ok(k_sem_take(&disconnected_sem, DISABLE_TIMEOUT), "No disconnection");
	zassert_equal(disconnected_count, 1U, "The disconnected callback ran %u times",
		      disconnected_count);

	bt_conn_drop(&test_conn);

	bt_conn_foreach(BT_CONN_TYPE_LE, count_conn, &count);
	zassert_equal(count, 0U, "%u connections are left", count);
}

/* Connect, and have the Host start a parameter update that waits for a command
 * buffer: the test takes all of them, onto @p held.
 */
static void start_param_update(sys_slist_t *held)
{
	struct bt_hci_cp_le_read_remote_features *cp;
	struct net_buf *buf;

	conn_update_count = 0U;
	disconnected_count = 0U;
	k_sem_reset(&disconnected_sem);

	connect_as_peripheral();

	/* The remote features tell the Host that the peer supports the
	 * Connection Parameters Request procedure too, so the update takes a
	 * command.
	 */
	buf = bt_hci_cmd_alloc(K_FOREVER);
	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	zassert_ok(bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_REMOTE_FEATURES, buf, NULL),
		   "Reading the remote features failed");

	/* With every command buffer taken, the update that the Host starts after
	 * the timeout waits for one.
	 */
	sys_slist_init(held);
	buf = bt_hci_cmd_alloc(K_NO_WAIT);
	while (buf != NULL) {
		net_buf_slist_put(held, buf);
		buf = bt_hci_cmd_alloc(K_NO_WAIT);
	}

	/* Past the timeout the Host starts the update, which then waits */
	(void)k_sleep(K_MSEC(CONFIG_BT_CONN_PARAM_UPDATE_TIMEOUT + 1));
}

static void release_bufs(sys_slist_t *held)
{
	struct net_buf *buf;

	buf = net_buf_slist_get(held);
	while (buf != NULL) {
		net_buf_unref(buf);
		buf = net_buf_slist_get(held);
	}
}

/* The connection that bt_disable() takes down is in the middle of a parameter
 * update that the Host started, which waits for a command buffer. The
 * disconnected callback has to run all the same, and the connection object has
 * to be let go of.
 */
static ZTEST(bt_disable, test_param_update_during_disable)
{
	sys_slist_t held;
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	start_param_update(&held);

	/* A thread above the Bluetooth workqueue that waits for a command buffer
	 * as well gets the next one, so its bt_disable() resets the controller and
	 * takes the connection down while the update is still in progress.
	 */
	disable_in_thread(ABOVE_BT_WORKQ_PRIO);
	k_yield();
	net_buf_unref(net_buf_slist_get(&held));
	err = k_thread_join(&disable_thread, DISABLE_TIMEOUT);
	/* Release the buffers before the checks: a failed check ends the test,
	 * and the buffers would stay allocated.
	 */
	release_bufs(&held);

	zassert_ok(err, "bt_disable() did not return");
	zassert_ok(disable_err, "Bluetooth disable failed (err %d)", disable_err);
	zassert_equal(conn_update_count, 1U, "The controller was asked for %u updates",
		      conn_update_count);
	expect_conn_released();
}

static K_SEM_DEFINE(syswq_release, 0, 1);

static void syswq_hold_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)k_sem_take(&syswq_release, K_FOREVER);
}

static K_WORK_DEFINE(syswq_hold_work, syswq_hold_handler);

/* The update timer of the connection that bt_disable() takes down expires
 * while bt_disable() waits for the system workqueue to notify what was sent on
 * the connection. The disconnected callback has to wait for that, and run once.
 */
static ZTEST(bt_disable, test_update_timer_during_disable)
{
	unsigned int early_count;
	bool waited;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	disconnected_count = 0U;
	k_sem_reset(&disconnected_sem);
	k_sem_reset(&syswq_release);

	connect_as_peripheral();

	/* With the system workqueue held up, bt_disable() takes the connection
	 * down and then waits there for longer than the update timeout.
	 */
	zassert_equal(k_work_submit(&syswq_hold_work), 1, "Holding the system workqueue failed");
	disable_in_thread(ABOVE_BT_WORKQ_PRIO);
	(void)k_sleep(K_MSEC(CONFIG_BT_CONN_PARAM_UPDATE_TIMEOUT + 1));

	waited = (k_thread_join(&disable_thread, K_NO_WAIT) == -EBUSY);
	early_count = disconnected_count;
	k_sem_give(&syswq_release);
	zassert_ok(k_thread_join(&disable_thread, DISABLE_TIMEOUT), "bt_disable() did not return");

	zassert_true(waited, "bt_disable() did not wait for the system workqueue");
	zassert_ok(disable_err, "Bluetooth disable failed (err %d)", disable_err);
	expect_conn_released();
	zassert_equal(early_count, 0U, "The disconnected callback ran %u times during the wait",
		      early_count);
}

BUILD_ASSERT(!IS_ENABLED(CONFIG_TEST_DISABLE_ON_SYSWQ) ||
		     (CONFIG_SYSTEM_WORKQUEUE_PRIORITY < K_PRIO_COOP(CONFIG_BT_RX_PRIO)),
	     "The system workqueue has to run above the Bluetooth workqueue");

static K_SEM_DEFINE(disable_done, 0, 1);

/* No command buffer is left when bt_disable() returns: the update, which waits
 * for one, has the buffer of the reset.
 */
static bool update_has_buf;

static void disable_handler(struct k_work *work)
{
	struct net_buf *buf;

	ARG_UNUSED(work);

	disable_err = bt_disable();

	buf = bt_hci_cmd_alloc(K_NO_WAIT);
	update_has_buf = (buf == NULL);
	if (buf != NULL) {
		net_buf_unref(buf);
	}

	k_sem_give(&disable_done);
}

static K_WORK_DEFINE(disable_work, disable_handler);

ZTEST_SUITE(bt_disable_syswq, NULL, NULL, NULL, NULL, NULL);

/* As in test_param_update_during_disable, with bt_disable() called on the
 * system workqueue, which transmits the HCI commands here. bt_disable() must
 * not wait for the update, which needs the system workqueue to send its
 * command.
 */
static ZTEST(bt_disable_syswq, test_param_update_during_disable_on_syswq)
{
	sys_slist_t held;
	int err;

	if (!IS_ENABLED(CONFIG_TEST_DISABLE_ON_SYSWQ)) {
		ztest_test_skip();
	}

	zassert_ok(bt_enable(NULL), "Bluetooth init failed");

	start_param_update(&held);

	/* The system workqueue runs above the Bluetooth workqueue here, so its
	 * bt_disable() gets the next command buffer, as the thread does in
	 * test_param_update_during_disable, and takes the connection down
	 * while the update is still in progress.
	 */
	zassert_equal(k_work_submit(&disable_work), 1, "Submitting bt_disable() failed");
	k_yield();
	net_buf_unref(net_buf_slist_get(&held));
	err = k_sem_take(&disable_done, DISABLE_TIMEOUT);
	/* Release the buffers before the checks: a failed check ends the test,
	 * and the buffers would stay allocated.
	 */
	release_bufs(&held);

	zassert_ok(err, "bt_disable() did not return");
	zassert_ok(disable_err, "Bluetooth disable failed (err %d)", disable_err);
	zassert_true(update_has_buf, "The update did not wait for a command buffer");
	expect_conn_released();
}

/* A connection is taken down when the controller fails the reset, as when it
 * does not, and one can be had again once Bluetooth is enabled.
 */
static ZTEST(bt_disable, test_reset_failure_with_conn)
{
	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	connect_as_peripheral();
	k_sem_reset(&disconnected_sem);

	reset_status = BT_HCI_ERR_HW_FAILURE;
	disable_reset_fails();
	zassert_ok(k_sem_take(&disconnected_sem, K_SECONDS(1)), "No disconnection");

	bt_conn_drop(&test_conn);

	reset_status = BT_HCI_ERR_SUCCESS;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	connect_as_peripheral();

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_drop(&test_conn);
}

/* A connection is taken down too when the reset cannot be sent. */
static ZTEST(bt_disable, test_reset_send_failure_with_conn)
{
	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	connect_as_peripheral();
	k_sem_reset(&disconnected_sem);

	cmd_send_err = -EIO;
	data_err = -EIO;
	disable_reset_fails();
	zassert_ok(k_sem_take(&disconnected_sem, K_SECONDS(1)), "No disconnection");

	bt_conn_drop(&test_conn);

	cmd_send_err = 0;
	data_err = 0;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	connect_as_peripheral();

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_drop(&test_conn);
}

/* The controller asks for the key of the connection, which the Host does not
 * have. The Host refuses with HCI_LE_Long_Term_Key_Request_Negative_Reply,
 * for whose response no sender waits.
 */
static void ltk_request_recv(void)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct bt_hci_evt_le_ltk_request *evt;
	struct bt_hci_evt_le_meta_event *meta;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + sizeof(*evt));
	meta = net_buf_add(buf, sizeof(*meta));
	meta->subevent = BT_HCI_EVT_LE_LTK_REQUEST;
	evt = net_buf_add(buf, sizeof(*evt));
	(void)memset(evt, 0, sizeof(*evt));
	evt->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	bt_hci_recv(dev, buf);
}

/* The Host gives up on a controller that does not respond to a command in
 * time, without asserting when no sender waits for the response. bt_disable()
 * then leaves the reset to the next bt_enable(), and says so, as that
 * controller may go on as well.
 */
static ZTEST(bt_disable, test_disable_after_ctlr_stopped)
{
	unsigned int resets;

	if (!IS_ENABLED(CONFIG_BT_LE_ENCRYPTION)) {
		ztest_test_skip();
	}

	connect_as_peripheral();
	k_sem_reset(&disconnected_sem);

	silent = true;
	ltk_request_recv();

	/* The command timeout of the Host is 10 s. */
	k_sleep(K_SECONDS(11));
	silent = false;

	resets = reset_count;
	disable_reset_fails();
	zassert_equal(reset_count, resets, "The controller was reset");
	zassert_ok(k_sem_take(&disconnected_sem, K_SECONDS(1)), "No disconnection");

	bt_conn_drop(&test_conn);

	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
}

/* A controller that stops responding right at the reset is given up on in
 * bt_disable() itself, which ends in the same way and not with an assertion.
 */
static ZTEST(bt_disable, test_disable_ctlr_stops_at_reset)
{
	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	silent = true;
	disable_reset_fails();
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);
	zassert_false(bt_is_ready(), "Bluetooth is ready after a disable");

	silent = false;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

/* A controller that has not been reset can report a disconnection until the
 * transport is closed, after the connection has been torn down. The report must
 * not be taken for the next connection that gets the same handle.
 */
static ZTEST(bt_disable, test_disconnection_at_close)
{
	struct bt_conn_info info;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	connect_as_peripheral();

	reset_status = BT_HCI_ERR_HW_FAILURE;
	disconnect_handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	disconnect_at_close = true;
	disable_reset_fails();

	bt_conn_drop(&test_conn);

	reset_status = BT_HCI_ERR_SUCCESS;
	disconnect_at_close = false;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	connect_as_peripheral();

	zassert_ok(bt_conn_get_info(test_conn, &info), "No connection info");
	zassert_equal(info.state, BT_CONN_STATE_CONNECTED, "The connection is in state %u",
		      info.state);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_drop(&test_conn);
}

static atomic_t conn_complete_sent;

static void conn_complete_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	conn_complete_recv(BT_HCI_ERR_SUCCESS);
	atomic_set(&conn_complete_sent, 1);
}

static K_WORK_DELAYABLE_DEFINE(conn_complete_work, conn_complete_handler);

/* bt_disable() lets go of the advertiser, while the controller goes on
 * advertising until it is reset and can report a connection until then. With
 * extended advertising built in and a controller without it, the Host has no
 * advertiser left to look at.
 */
static ZTEST(bt_disable, test_connection_during_disable)
{
	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U),
		   "Advertising failed to start");

	atomic_clear(&conn_complete_sent);
	reset_rsp_delay = K_MSEC(20);
	(void)k_work_schedule(&conn_complete_work, K_MSEC(10));

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_true(atomic_get(&conn_complete_sent) != 0, "The connection was not reported");
}

/* The same for the end of directed advertising, which arrives once the driver
 * has failed to close the transport and the Host processes what it receives
 * again.
 */
static ZTEST(bt_disable, test_adv_timeout_after_close_failure)
{
	int err;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	zassert_ok(bt_le_adv_start(BT_LE_ADV_NCONN, NULL, 0U, NULL, 0U),
		   "Advertising failed to start");

	close_err = -EIO;
	err = bt_disable();
	zassert_equal(err, -EIO, "bt_disable() gave %d (!= %d)", err, -EIO);

	conn_complete_recv(BT_HCI_ERR_ADV_TIMEOUT);
	k_sleep(K_MSEC(10));

	close_err = 0;
	zassert_ok(bt_disable(), "Retrying the disable failed");
}

/* The controller reports completed packets for the connection */
static void num_completed_recv(const struct device *dev, uint16_t count)
{
	struct bt_hci_evt_num_completed_packets *evt;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_NUM_COMPLETED_PACKETS, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_NUM_COMPLETED_PACKETS, sizeof(*evt) + sizeof(evt->h[0]));
	evt = net_buf_add(buf, sizeof(*evt) + sizeof(evt->h[0]));
	evt->num_handles = 1U;
	evt->h[0].handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	evt->h[0].count = sys_cpu_to_le16(count);
	bt_hci_recv(dev, buf);
}

/* Once a connection is on its way down its unacknowledged packets have been
 * returned, so there is nothing left for a completion to find. It comes to this
 * when the thread that handles the event preempts the teardown of a connection
 * in bt_disable() with a controller that has not been reset. Here the
 * disconnection is reported first, which takes the connection to the same state.
 */
static ZTEST(bt_disable, test_completed_packets_after_disconnection)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	connect_as_peripheral();
	k_sem_reset(&disconnected_sem);

	disconnect_handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	disconn_complete_recv(dev);
	num_completed_recv(dev, 1U);

	zassert_ok(k_sem_take(&disconnected_sem, K_SECONDS(1)), "No disconnection");
	bt_conn_drop(&test_conn);
}

ZTEST_SUITE(bt_conn_tx, NULL, NULL, before, NULL, NULL);

/* When the driver fails to send a data packet the Host gives the connection up.
 * It finds that out in the TX processor, which is what transmits the command
 * that disconnects, and so cannot be what waits for it. Nothing more is sent on
 * the connection, or accepted for it, while the controller takes its time to
 * respond to the command.
 */
static ZTEST(bt_conn_tx, test_data_send_failure)
{
	const uint8_t value = 0U;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	connect_as_peripheral();
	(void)k_sem_take(&disconnected_sem, K_NO_WAIT);

	data_err = -EIO;
	disconnect_rsp_delay = K_MSEC(20);
	zassert_ok(bt_gatt_write_without_response(test_conn, 1U, &value, sizeof(value), false),
		   "Failed to queue the first packet");

	k_sleep(K_MSEC(10));
	zassert_equal(data_count, 1U, "The driver was given %u data packets", data_count);
	zassert_equal(disconnect_count, 1U, "The controller was told to disconnect %u times",
		      disconnect_count);

	zassert_equal(bt_gatt_write_without_response(test_conn, 1U, &value, sizeof(value), false),
		      -ENOTCONN, "A packet was accepted for a connection that is given up");

	zassert_ok(k_sem_take(&disconnected_sem, K_SECONDS(1)), "No disconnection");
	zassert_equal(data_count, 1U, "The driver was given %u data packets", data_count);
	zassert_equal(disconnect_count, 1U, "The controller was told to disconnect %u times",
		      disconnect_count);

	bt_conn_drop(&test_conn);
}

/* A connection that the controller refuses to disconnect stays, and goes on
 * sending what was held back while the Host tried.
 */
static ZTEST(bt_conn_tx, test_data_send_failure_disconnect_rejected)
{
	const uint8_t value = 0U;
	struct bt_conn_info info;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	connect_as_peripheral();

	data_err = -EIO;
	disconnect_rsp_delay = K_MSEC(20);
	disconnect_status = BT_HCI_ERR_CMD_DISALLOWED;

	/* Both packets are queued before the TX processor gets to the first */
	k_sched_lock();
	zassert_ok(bt_gatt_write_without_response(test_conn, 1U, &value, sizeof(value), false),
		   "Failed to queue the first packet");
	zassert_ok(bt_gatt_write_without_response(test_conn, 1U, &value, sizeof(value), false),
		   "Failed to queue the second packet");
	k_sched_unlock();

	k_sleep(K_MSEC(10));
	zassert_equal(data_count, 1U, "The driver was given %u data packets", data_count);
	zassert_equal(disconnect_count, 1U, "The controller was told to disconnect %u times",
		      disconnect_count);

	/* The driver works again, but the second packet stays where it is */
	data_err = 0;
	zassert_equal(data_count, 1U, "The driver was given %u data packets", data_count);

	k_sleep(K_MSEC(20));
	zassert_equal(data_count, 2U, "The driver was given %u data packets", data_count);
	zassert_equal(disconnect_count, 1U, "The controller was told to disconnect %u times",
		      disconnect_count);
	zassert_ok(bt_conn_get_info(test_conn, &info), "No connection info");
	zassert_equal(info.state, BT_CONN_STATE_CONNECTED, "The connection is in state %u",
		      info.state);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_drop(&test_conn);
}

/* Data signing has been removed: a Write Without Response that asks for it on
 * a connection that is not encrypted fails, and what is sent after it still
 * goes out.
 */
static ZTEST(bt_conn_tx, test_write_without_response_signed)
{
	const uint8_t value = 0U;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	connect_as_peripheral();

	zexpect_equal(bt_gatt_write_without_response(test_conn, 1U, &value, sizeof(value), true),
		      -ENOTSUP, "Signing was not refused");
	zassert_ok(bt_gatt_write_without_response(test_conn, 1U, &value, sizeof(value), false),
		   "Failed to queue the write");

	/* The TX processor sends it once this thread waits: the timeout only bounds a failure */
	zassert_ok(k_sem_take(&data_sem, K_SECONDS(1)), "The write was not sent");
	zexpect_equal(data_count, 1U, "The driver was given %u data packets", data_count);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_drop(&test_conn);
}

/* A dynamic LE L2CAP channel ID that no channel has: the Host drops what the
 * peer sends on it, once it has received it.
 */
#define TEST_UNKNOWN_CID 0x007FU

/* The peer sends an L2CAP PDU on the connection */
static void l2cap_pdu_recv(uint16_t cid, const uint8_t *data, uint16_t len)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct bt_hci_acl_hdr *hdr;
	struct net_buf *buf;

	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->handle = sys_cpu_to_le16(bt_acl_handle_pack(TEST_CONN_HANDLE, BT_ACL_START));
	hdr->len = sys_cpu_to_le16(BT_L2CAP_HDR_SIZE + len);
	net_buf_add_le16(buf, len);
	net_buf_add_le16(buf, cid);
	net_buf_add_mem(buf, data, len);
	bt_hci_recv(dev, buf);
}

static void host_ncp_reset(void)
{
	atomic_clear(&host_ncp_num);
	k_sem_reset(&host_ncp_sem);
}

/* The Host reports nothing more */
static void expect_no_more_host_ncp(void)
{
	/* Not in the assertion, whose message would count before the wait */
	int err = k_sem_take(&host_ncp_sem, K_MSEC(100));

	zassert_equal(err, -EAGAIN, "%ld Host Number Of Completed Packets commands",
		      (long)atomic_get(&host_ncp_num));
}

/* The Host reports count completed packets for handle, in a command for that
 * connection alone, and reports nothing else.
 */
static void expect_host_ncp(uint16_t handle, uint16_t count)
{
	zassert_ok(k_sem_take(&host_ncp_sem, K_SECONDS(1)),
		   "No Host Number Of Completed Packets command");
	zassert_equal(host_ncp_log[0].num_handles, 1U, "Reported for %u connections",
		      host_ncp_log[0].num_handles);
	zassert_equal(host_ncp_log[0].handle, handle, "Reported for handle 0x%04x",
		      host_ncp_log[0].handle);
	zassert_equal(host_ncp_log[0].count, count, "Reported %u packets", host_ncp_log[0].count);
	expect_no_more_host_ncp();
}

ZTEST_SUITE(bt_host_ncp, NULL, NULL, before, NULL, NULL);

/* A received packet that is dropped before the Host has looked up its
 * connection is reported for none, and in particular not for the first
 * connection, which the zeroed metadata of the buffer would name. The packet
 * that the Host does receive is reported for its connection.
 */
static ZTEST(bt_host_ncp, test_dropped_packets_not_reported)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	const uint8_t data = 0x00U;
	struct net_buf *buf;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE) ||
	    !IS_ENABLED(CONFIG_BT_HCI_ACL_FLOW_CONTROL)) {
		ztest_test_skip();
	}

	connect_as_peripheral();
	host_ncp_reset();

	/* The driver gives up on a packet that it had a buffer for */
	net_buf_unref(bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER));

	/* A packet too short for its header */
	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	net_buf_add_le16(buf, bt_acl_handle_pack(TEST_CONN_HANDLE, BT_ACL_START));
	bt_hci_recv(dev, buf);

	l2cap_pdu_recv(TEST_UNKNOWN_CID, &data, sizeof(data));
	expect_host_ncp(TEST_CONN_HANDLE, 1U);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_drop(&test_conn);
}

/* A packet that carries less data than its ACL header says is dropped, and
 * reported as completed for its connection.
 */
static ZTEST(bt_host_ncp, test_length_mismatch_reported)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct bt_hci_acl_hdr *hdr;
	struct net_buf *buf;

	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE) ||
	    !IS_ENABLED(CONFIG_BT_HCI_ACL_FLOW_CONTROL)) {
		ztest_test_skip();
	}

	connect_as_peripheral();
	host_ncp_reset();

	/* An L2CAP PDU of one byte, without that byte */
	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->handle = sys_cpu_to_le16(bt_acl_handle_pack(TEST_CONN_HANDLE, BT_ACL_START));
	hdr->len = sys_cpu_to_le16(BT_L2CAP_HDR_SIZE + 1U);
	net_buf_add_le16(buf, 1U);
	net_buf_add_le16(buf, TEST_UNKNOWN_CID);
	bt_hci_recv(dev, buf);

	expect_host_ncp(TEST_CONN_HANDLE, 1U);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_unref(test_conn);
	test_conn = NULL;
}
#endif /* CONFIG_BT_PERIPHERAL && CONFIG_BT_GATT_CLIENT */

#if defined(CONFIG_BT_OBSERVER)
static K_THREAD_STACK_DEFINE(scan_stop_stack,
			     CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread scan_stop_thread;
static bool scan_stopped_during_reset;
static bool scan_stop_returned;
static int scan_stop_err;

static void scan_stop_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	scan_stopped_during_reset = !bt_is_ready() && k_work_delayable_is_pending(&reset_rsp_work);
	scan_stop_err = bt_le_scan_stop();
	scan_stop_returned = true;
}

/* An application thread that stops scanning while bt_disable() waits for the
 * controller to be reset holds the locks of the scanner while it waits for the
 * command buffer, which the reset has. It gets the buffer only after the reset
 * has completed, the Host has reset the scanner state and closed the
 * transport, so the command fails. If it gets the buffer before the close, as
 * it can with connections, the command is dropped at the close instead. The
 * call must still return and release the locks.
 */
static ZTEST(bt_disable, test_scan_stop_during_disable)
{
	if (IS_ENABLED(CONFIG_TEST_DRIVER_NO_CLOSE)) {
		ztest_test_skip();
	}

	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL), "Scanning failed to start");

	scan_stopped_during_reset = false;
	scan_stop_returned = false;
	reset_rsp_delay = K_MSEC(20);

	/* Lower in priority than the test thread, so that it runs only while
	 * bt_disable() waits, and is not run again before bt_disable() returns.
	 */
	(void)k_thread_create(&scan_stop_thread, scan_stop_stack,
			      K_THREAD_STACK_SIZEOF(scan_stop_stack), scan_stop_entry, NULL, NULL,
			      NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_MSEC(10));

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_ok(k_thread_join(&scan_stop_thread, K_SECONDS(1)), "The stop did not return");

	zassert_true(scan_stopped_during_reset, "Scanning was not stopped during the reset");
	zassert_true(scan_stop_returned, "bt_le_scan_stop() did not return");
	zassert_true((scan_stop_err == -EHOSTDOWN) || (scan_stop_err == -EIO),
		     "bt_le_scan_stop() gave %d", scan_stop_err);

	/* The scanner is usable after the next enable */
	reset_rsp_delay = K_NO_WAIT;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL), "Scanning failed to start");
	zassert_ok(bt_le_scan_stop(), "Scanning failed to stop");
}
#endif /* CONFIG_BT_OBSERVER */

#if defined(CONFIG_TEST_DRIVER_STATE_REPORT)
#define TEST_SENDERS 2

static K_SEM_DEFINE(unavailable_sem, 0, 1);

/* What the unavailable callback found */
static bool ready_at_unavailable;
#if defined(CONFIG_BT_PERIPHERAL) && defined(CONFIG_BT_GATT_CLIENT)
static bool disconnected_at_unavailable;
#endif
static bool available_at_unavailable;

static struct bt_dev *reported_dev;

static void ctlr_unavailable(struct bt_dev *dev)
{
	reported_dev = dev;
	ready_at_unavailable = bt_is_ready();
#if defined(CONFIG_BT_PERIPHERAL) && defined(CONFIG_BT_GATT_CLIENT)
	disconnected_at_unavailable = k_sem_count_get(&disconnected_sem) != 0U;
#endif
	available_at_unavailable = k_sem_count_get(&available_sem) != 0U;
	k_sem_give(&unavailable_sem);
}

static void ctlr_available(struct bt_dev *dev)
{
	reported_dev = dev;
	k_sem_give(&available_sem);
}

BT_CONTROLLER_CB_DEFINE(ctlr_callbacks) = {
	.unavailable = ctlr_unavailable,
	.available = ctlr_available,
};

/* send() fails from before the report, as the driver API documents */
static void ctlr_lost(void)
{
	cmd_send_err = -EIO;
	data_err = -EIO;
	bt_hci_report_unavailable(DEVICE_DT_GET(DT_DRV_INST(0)));
}

static void ctlr_back(void)
{
	cmd_send_err = 0;
	data_err = 0;
	silent = false;
	bt_hci_report_available(DEVICE_DT_GET(DT_DRV_INST(0)));
}

static void expect_unavailable(void)
{
	zassert_ok(k_sem_take(&unavailable_sem, K_SECONDS(1)), "No unavailable callback");
	zassert_not_null(reported_dev, "No Host instance in the callback");
	zassert_false(ready_at_unavailable, "Bluetooth was ready in the callback");
	zassert_false(bt_is_ready(), "Bluetooth is ready after the callback");
}

static void expect_enable_after_back(void)
{
	ctlr_back();
	zassert_ok(k_sem_take(&available_sem, K_SECONDS(1)), "No available callback");
	zassert_ok(bt_enable(NULL), "Bluetooth init after the controller is back failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready after init");
}

static void lost_isr(const void *arg)
{
	ARG_UNUSED(arg);

	ctlr_lost();
}

static void lost_before(void *fixture)
{
	before(fixture);

	k_sem_reset(&unavailable_sem);
	k_sem_reset(&available_sem);
#if defined(CONFIG_BT_PERIPHERAL) && defined(CONFIG_BT_GATT_CLIENT)
	k_sem_reset(&disconnected_sem);
#endif
}

ZTEST_SUITE(bt_hci_lost, NULL, NULL, lost_before, NULL, NULL);

/* Bluetooth is disabled without a reset, which nothing would answer, and can be
 * enabled again.
 */
static ZTEST(bt_hci_lost, test_lost)
{
	int err;

	zassert_ok(bt_le_adv_start(BT_LE_ADV_NCONN, NULL, 0U, NULL, 0U),
		   "Advertising failed to start");

	/* A command is refused from the report on, before the disable has run */
	k_sched_lock();
	ctlr_lost();
	err = bt_hci_cmd_send(BT_HCI_OP_READ_LOCAL_VERSION_INFO, NULL);
	k_sched_unlock();
	zassert_equal(err, -EHOSTDOWN, "A command after the report gave %d", err);

	expect_unavailable();

	zassert_equal(reset_count, 0U, "The controller was reset %u times", reset_count);
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);
	zassert_equal(bt_disable(), -EALREADY, "Bluetooth was not disabled already");

	expect_enable_after_back();
	zassert_equal(reset_count, 1U, "The controller was reset %u times", reset_count);

	/* The advertising set of the previous run is gone */
	zassert_ok(bt_le_adv_start(BT_LE_ADV_NCONN, NULL, 0U, NULL, 0U),
		   "Advertising failed to start after the controller is back");
	zassert_ok(bt_le_adv_stop(), "Advertising failed to stop");
}

/* A driver can report from an interrupt, such as that of a reset line */
static ZTEST(bt_hci_lost, test_lost_from_isr)
{
	irq_offload(lost_isr, NULL);
	expect_unavailable();

	zassert_equal(close_count, 1U, "close() was called %u times", close_count);

	expect_enable_after_back();
}

#if defined(CONFIG_BT_PERIPHERAL) && defined(CONFIG_BT_GATT_CLIENT)
/* A connection has gone by the time that the application is told. */
static ZTEST(bt_hci_lost, test_lost_with_conn)
{
	connect_as_peripheral();
	k_sem_reset(&disconnected_sem);

	ctlr_lost();
	expect_unavailable();

	zassert_true(disconnected_at_unavailable, "No disconnection before the callback");

	bt_conn_unref(test_conn);
	test_conn = NULL;

	expect_enable_after_back();
	connect_as_peripheral();

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	bt_conn_unref(test_conn);
	test_conn = NULL;
}
#endif

static K_THREAD_STACK_ARRAY_DEFINE(sender_stacks, TEST_SENDERS,
				   CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread sender_threads[TEST_SENDERS];

static void sender_entry(void *p1, void *p2, void *p3)
{
	int *err = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	*err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_VERSION_INFO, NULL, NULL);
}

/* The commands that are waiting, one for its response and one for its turn,
 * fail at once instead of running into the assert of the command timeout.
 */
static ZTEST(bt_hci_lost, test_lost_with_commands_waiting)
{
	int errs[TEST_SENDERS];

	silent = true;

	ARRAY_FOR_EACH(sender_threads, i) {
		k_thread_create(&sender_threads[i], sender_stacks[i],
				K_THREAD_STACK_SIZEOF(sender_stacks[i]), sender_entry, &errs[i],
				NULL, NULL, CONFIG_ZTEST_THREAD_PRIORITY, 0, K_NO_WAIT);
	}
	k_sleep(K_MSEC(100));
	zassert_equal(cmd_count, 1U, "%u commands were sent, not one", cmd_count);

	ctlr_lost();

	ARRAY_FOR_EACH(sender_threads, i) {
		zassert_ok(k_thread_join(&sender_threads[i], K_SECONDS(1)),
			   "Sender %zu is still waiting", i);
		zassert_true(errs[i] < 0, "Sender %zu got %d", i, errs[i]);
	}

	expect_unavailable();
	expect_enable_after_back();
}

static K_SEM_DEFINE(workq_sender_sem, 0, 1);
static int workq_sender_err;

static void workq_sender_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	workq_sender_err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_VERSION_INFO, NULL, NULL);
	k_sem_give(&workq_sender_sem);
}

static K_WORK_DEFINE(workq_sender_work, workq_sender_handler);

/* An event handler can send a command on the Bluetooth workqueue, and wait for it
 * there. The disable runs on that workqueue, so it can only come after that.
 */
static ZTEST(bt_hci_lost, test_lost_with_sender_on_workq)
{
	int err;

	silent = true;

	k_thread_create(&sender_threads[0], sender_stacks[0],
			K_THREAD_STACK_SIZEOF(sender_stacks[0]), sender_entry, &err, NULL, NULL,
			CONFIG_ZTEST_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_sleep(K_MSEC(100));

	(void)bt_work_submit(&workq_sender_work);
	k_sleep(K_MSEC(100));
	zassert_equal(cmd_count, 1U, "%u commands were sent, not one", cmd_count);

	ctlr_lost();

	zassert_ok(k_sem_take(&workq_sender_sem, K_SECONDS(1)), "The sender is still waiting");
	zassert_true(workq_sender_err < 0, "The sender got %d", workq_sender_err);
	zassert_ok(k_thread_join(&sender_threads[0], K_SECONDS(1)), "The first sender is waiting");
	zassert_true(err < 0, "The first sender got %d", err);

	expect_unavailable();
	expect_enable_after_back();
}

static K_SEM_DEFINE(syswq_sender_sem, 0, 1);
static int syswq_sender_err;

static void syswq_sender_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	syswq_sender_err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_VERSION_INFO, NULL, NULL);
	k_sem_give(&syswq_sender_sem);
}

static K_WORK_DEFINE(syswq_sender_work, syswq_sender_handler);

/* Without a TX processor thread, a sender on the system workqueue sends its
 * command itself and waits for the credit of the command before it. Nothing else
 * that runs on that workqueue can release it, the disable included.
 */
static ZTEST(bt_hci_lost, test_lost_with_sender_on_syswq)
{
	int err;

	if (IS_ENABLED(CONFIG_BT_TX_PROCESSOR_THREAD)) {
		ztest_test_skip();
	}

	silent = true;

	k_thread_create(&sender_threads[0], sender_stacks[0],
			K_THREAD_STACK_SIZEOF(sender_stacks[0]), sender_entry, &err, NULL, NULL,
			CONFIG_ZTEST_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_sleep(K_MSEC(100));

	k_work_submit(&syswq_sender_work);
	k_sleep(K_MSEC(100));
	zassert_equal(cmd_count, 1U, "%u commands were sent, not one", cmd_count);

	ctlr_lost();

	zassert_ok(k_sem_take(&syswq_sender_sem, K_SECONDS(1)), "The sender is still waiting");
	zassert_true(syswq_sender_err < 0, "The sender got %d", syswq_sender_err);
	zassert_ok(k_thread_join(&sender_threads[0], K_SECONDS(1)), "The first sender is waiting");
	zassert_true(err < 0, "The first sender got %d", err);

	expect_unavailable();
	expect_enable_after_back();
}

#if defined(CONFIG_BT_PERIPHERAL) && defined(CONFIG_BT_GATT_CLIENT)
/* The sender on the system workqueue drains the queue up to its own command,
 * which stops at the loss, with the second sender's command ahead of its own.
 * The teardown of a connection waits for that workqueue, so the command has to
 * be failed ahead of the teardown.
 */
static ZTEST(bt_hci_lost, test_lost_with_conn_and_sender_on_syswq)
{
	int errs[TEST_SENDERS];

	if (IS_ENABLED(CONFIG_BT_TX_PROCESSOR_THREAD)) {
		ztest_test_skip();
	}

	connect_as_peripheral();
	cmd_count = 0U;
	silent = true;

	ARRAY_FOR_EACH(sender_threads, i) {
		k_thread_create(&sender_threads[i], sender_stacks[i],
				K_THREAD_STACK_SIZEOF(sender_stacks[i]), sender_entry, &errs[i],
				NULL, NULL, CONFIG_ZTEST_THREAD_PRIORITY, 0, K_NO_WAIT);
		k_sleep(K_MSEC(100));
	}

	k_work_submit(&syswq_sender_work);
	k_sleep(K_MSEC(100));
	zassert_equal(cmd_count, 1U, "%u commands were sent, not one", cmd_count);

	ctlr_lost();

	zassert_ok(k_sem_take(&syswq_sender_sem, K_SECONDS(1)), "The sender is still waiting");
	zassert_true(syswq_sender_err < 0, "The sender got %d", syswq_sender_err);

	ARRAY_FOR_EACH(sender_threads, i) {
		zassert_ok(k_thread_join(&sender_threads[i], K_SECONDS(1)), "Sender %zu is waiting",
			   i);
		zassert_true(errs[i] < 0, "Sender %zu got %d", i, errs[i]);
	}

	expect_unavailable();
	bt_conn_drop(&test_conn);
	expect_enable_after_back();
}
#endif /* CONFIG_BT_PERIPHERAL && CONFIG_BT_GATT_CLIENT */

#if defined(CONFIG_BT_OBSERVER)
/* A controller that comes back can deliver a report before bt_enable() resets
 * it, as one that could not be reset can. The scan that it belongs to ended with
 * the loss, and its callback must not run.
 */
static ZTEST(bt_hci_lost, test_scan_report_after_lost)
{
	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, scan_report), "Scanning failed to start");
	atomic_clear(&scan_report_count);

	ctlr_lost();
	expect_unavailable();

	/* The Host goes on to process the report during the reset */
	reset_rsp_delay = K_MSEC(20);
	adv_report_at_open = true;
	expect_enable_after_back();

	zassert_equal(atomic_get(&scan_report_count), 0, "The scan callback ran %ld times",
		      (long)atomic_get(&scan_report_count));
}
#endif /* CONFIG_BT_OBSERVER */

/* As above, for a driver that reports while it has a command in its hands */
static ZTEST(bt_hci_lost, test_lost_in_send)
{
	int err;

	lost_in_send = true;
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_VERSION_INFO, NULL, NULL);
	zassert_true(err < 0, "The command got %d", err);

	expect_unavailable();
	expect_enable_after_back();
}

/* As above, with the send failing too, so the command has two ways to complete */
static ZTEST(bt_hci_lost, test_lost_in_failing_send)
{
	int err;

	lost_in_send = true;
	lost_in_send_err = -EIO;
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_VERSION_INFO, NULL, NULL);
	zassert_true(err < 0, "The command got %d", err);

	expect_unavailable();
	expect_enable_after_back();
}

static K_THREAD_STACK_DEFINE(lost_enable_stack,
			     CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread lost_enable_thread;

static void lost_enable_entry(void *p1, void *p2, void *p3)
{
	int *err = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	*err = bt_enable(NULL);
}

/* bt_enable() fails, and the disable waits for it to do so */
static ZTEST(bt_hci_lost, test_lost_during_enable)
{
	int err;

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	close_count = 0U;

	silent = true;
	k_thread_create(&lost_enable_thread, lost_enable_stack,
			K_THREAD_STACK_SIZEOF(lost_enable_stack), lost_enable_entry, &err, NULL,
			NULL, CONFIG_ZTEST_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_sleep(K_MSEC(100));

	ctlr_lost();

	zassert_ok(k_thread_join(&lost_enable_thread, K_SECONDS(1)),
		   "bt_enable() is still waiting");
	zassert_true(err < 0, "bt_enable() gave %d", err);

	expect_unavailable();
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);

	expect_enable_after_back();
}

/* The transport that the driver has opened is closed again */
static ZTEST(bt_hci_lost, test_lost_in_open)
{
	int err;

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	close_count = 0U;

	/* Refused by the Host, not by a failing send() of the driver */
	lost_in_open = true;
	err = bt_enable(NULL);
	zassert_equal(err, -EHOSTDOWN, "bt_enable() gave %d (!= %d)", err, -EHOSTDOWN);
	zassert_equal(open_close_count, 0U, "close() was called during open()");

	expect_unavailable();
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);

	expect_enable_after_back();
}

/* A driver that fails the open has no transport left to close */
static ZTEST(bt_hci_lost, test_lost_in_failed_open)
{
	zassert_ok(bt_disable(), "Bluetooth disable failed");
	close_count = 0U;

	lost_in_open = true;
	open_err = -EIO;
	zassert_equal(bt_enable(NULL), -EIO, "bt_enable() did not fail with the open");
	open_err = 0;

	expect_unavailable();
	zassert_equal(close_count, 0U, "close() was called %u times", close_count);

	expect_enable_after_back();
}

/* With a driver that cannot tell that the controller is back, the application
 * tries. A failed try leaves the transport open, as any failed enable does, and
 * the disable that closes it cannot reset the controller.
 */
static ZTEST(bt_hci_lost, test_enable_before_back)
{
	ctlr_lost();
	expect_unavailable();

	zassert_true(bt_enable(NULL) < 0, "bt_enable() succeeded without a controller");
	disable_reset_fails();

	expect_enable_after_back();
}

/* The application is told in the order that the driver reported, and only once
 * Bluetooth has been disabled.
 */
static ZTEST(bt_hci_lost, test_lost_and_back_at_once)
{
	ctlr_lost();
	ctlr_back();

	expect_unavailable();
	zassert_false(available_at_unavailable, "Told of the return before the loss");
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);
	zassert_ok(k_sem_take(&available_sem, K_SECONDS(1)), "No available callback");

	zassert_ok(bt_enable(NULL), "Bluetooth init after the controller is back failed");
}

/* A return that the controller did not stay back for is not reported */
static ZTEST(bt_hci_lost, test_lost_again_before_told)
{
	ctlr_lost();
	ctlr_back();
	ctlr_lost();

	expect_unavailable();
	zassert_equal(k_sem_take(&available_sem, K_MSEC(100)), -EAGAIN, "Told of an old return");

	expect_enable_after_back();
}

/* With the transport closed there is nothing to tear down, only the news */
static ZTEST(bt_hci_lost, test_reports_while_closed)
{
	zassert_ok(bt_disable(), "Bluetooth disable failed");
	close_count = 0U;

	ctlr_lost();
	expect_unavailable();
	zassert_equal(close_count, 0U, "close() was called %u times", close_count);

	expect_enable_after_back();
}

/* The application is not told in the middle of a disable */
static ZTEST(bt_hci_lost, test_available_during_disable)
{
	available_in_close = true;
	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_false(available_told_in_close, "Told of the return during the disable");

	zassert_ok(k_sem_take(&available_sem, K_SECONDS(1)), "No available callback");
}

#if defined(CONFIG_BT_SETTINGS)
static void settings_suite_before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_reset(&unavailable_sem);
	k_sem_reset(&available_sem);
	close_count = 0U;
}

ZTEST_SUITE(bt_hci_lost_settings, NULL, NULL, settings_suite_before, NULL, NULL);

static void enable_with_settings(void)
{
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	zassert_false(bt_is_ready(), "Bluetooth is ready before the settings are loaded");
	zassert_ok(settings_load_subtree("bt"), "Loading the settings failed");
	zassert_true(bt_is_ready(), "Bluetooth is not ready with the settings loaded");
}

/* An application that does not get to load the settings does not keep the
 * initialization from ending, as nothing commits them with the transport lost.
 */
static ZTEST(bt_hci_lost_settings, test_lost_before_settings)
{
	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	zassert_false(bt_is_ready(), "Bluetooth is ready before the settings are loaded");

	ctlr_lost();
	expect_unavailable();
	zassert_equal(close_count, 1U, "close() was called %u times", close_count);

	ctlr_back();
	zassert_ok(k_sem_take(&available_sem, K_SECONDS(1)), "No available callback");
	enable_with_settings();

	zassert_ok(bt_disable(), "Bluetooth disable failed");
}

static void lost_and_store_isr(const void *arg)
{
	ARG_UNUSED(arg);

	ctlr_lost();
	(void)bt_settings_store_id();
}

/* A store behind the disable on the Bluetooth workqueue cannot be waited for there */
static ZTEST(bt_hci_lost_settings, test_lost_with_store_pending)
{
	enable_with_settings();

	irq_offload(lost_and_store_isr, NULL);
	expect_unavailable();

	ctlr_back();
	zassert_ok(k_sem_take(&available_sem, K_SECONDS(1)), "No available callback");
}
#endif /* CONFIG_BT_SETTINGS */

BUILD_ASSERT(DT_SAME_NODE(DT_DRV_INST(0), DT_CHOSEN(zephyr_bt_hci)),
	     "The tests take instance 0 for the one that the Host uses");

static K_SEM_DEFINE(other_state_sem, 0, 1);
static const struct device *other_state_dev;
static bool other_state_available;

static void other_state_cb(const struct device *dev, bool available)
{
	other_state_dev = dev;
	other_state_available = available;
	k_sem_give(&other_state_sem);
}

/* Each instance has a user of its own, here the Host and this test, and neither
 * hears of what happens to the controller of the other.
 */
static ZTEST(bt_hci_lost, test_other_instance)
{
	const struct device *other = DEVICE_DT_GET(DT_DRV_INST(1));

	k_sem_reset(&other_state_sem);
	zassert_ok(bt_hci_state_cb_set(other, other_state_cb), "Setting the callback failed");

	bt_hci_report_unavailable(other);
	zassert_ok(k_sem_take(&other_state_sem, K_SECONDS(1)), "No report for the other instance");
	zassert_equal(other_state_dev, other, "The report is for %p", other_state_dev);
	zassert_false(other_state_available, "The report is not the one made");

	bt_hci_report_available(other);
	zassert_ok(k_sem_take(&other_state_sem, K_SECONDS(1)), "No report for the other instance");
	zassert_true(other_state_available, "The report is not the one made");

	zassert_equal(k_sem_take(&unavailable_sem, K_MSEC(50)), -EAGAIN, "The Host took a report");
	zassert_equal(k_sem_take(&available_sem, K_NO_WAIT), -EBUSY, "The Host took a report");
	zassert_true(bt_is_ready(), "Bluetooth was disabled for another instance");
	zassert_equal(close_count, 0U, "close() was called %u times", close_count);

	ctlr_lost();
	expect_unavailable();
	zassert_equal(k_sem_take(&other_state_sem, K_MSEC(50)), -EAGAIN, "A report of the Host's");

	zassert_ok(bt_hci_state_cb_set(other, NULL), "Removing the callback failed");

	expect_enable_after_back();
}

/* The reports of a device go to one user, as its transport does */
static ZTEST(bt_hci_lost, test_state_cb_one_user)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));

	zassert_equal(bt_hci_state_cb_set(dev, other_state_cb), -EALREADY,
		      "The callback of the Host was replaced");

	ctlr_lost();
	expect_unavailable();

	/* With another user on the device, the Host does not start */
	zassert_ok(bt_hci_state_cb_set(dev, NULL), "Removing the callback failed");
	zassert_ok(bt_hci_state_cb_set(dev, other_state_cb), "Setting the callback failed");
	cmd_send_err = 0;
	data_err = 0;
	zassert_equal(bt_enable(NULL), -EALREADY, "bt_enable() started on another user's device");

	zassert_ok(bt_hci_state_cb_set(dev, NULL), "Removing the callback failed");
	zassert_ok(bt_enable(NULL), "Bluetooth init without the other user failed");
}
#endif /* CONFIG_TEST_DRIVER_STATE_REPORT */
