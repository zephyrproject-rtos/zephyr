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
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_error_hook.h>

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
	/* LE supported and BR/EDR not supported. */
	rp->features[4] = BIT(5) | BIT(6);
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

	/* Without extended advertising, so that connections are made as in the
	 * other scenarios
	 */
	if (IS_ENABLED(CONFIG_BT_PER_ADV_SYNC)) {
		rp->features[BT_LE_FEAT_BIT_PER_ADV / 8U] |= BIT(BT_LE_FEAT_BIT_PER_ADV % 8U);
		rp->features[BT_LE_FEAT_BIT_PAST_RECV / 8U] |= BIT(BT_LE_FEAT_BIT_PAST_RECV % 8U);
	}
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

BUILD_ASSERT(LONG_RSP_SIZE > CONFIG_BT_BUF_EVT_RX_SIZE);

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
static unsigned int close_count;
static int close_err;
static bool silent;
static bool stops;
static bool blocks;

/* What the driver's send() is to return for a data packet */
static int data_err;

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
 * responds with, and the connection that the command was for.
 */
static k_timeout_t disconnect_rsp_delay;
static uint8_t disconnect_status;
static uint16_t disconnect_handle;

/* Whether the transport was still open when the disconnect command arrived */
static bool disconnect_before_close;

/* The controller accepts the command and the connection is gone, unless it is
 * to reject the command.
 */
static void disconnect_rsp_handler(struct k_work *work)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct bt_hci_evt_disconn_complete *complete;
	struct net_buf *evt;

	ARG_UNUSED(work);

	bt_hci_recv(dev, cmd_status(disconnect_status, BT_HCI_OP_DISCONNECT));

	if (disconnect_status != BT_HCI_ERR_SUCCESS) {
		return;
	}

	evt = bt_buf_get_evt(BT_HCI_EVT_DISCONN_COMPLETE, false, K_FOREVER);
	evt_create(evt, BT_HCI_EVT_DISCONN_COMPLETE, sizeof(*complete));
	complete = net_buf_add(evt, sizeof(*complete));
	complete->status = BT_HCI_ERR_SUCCESS;
	complete->handle = disconnect_handle;
	complete->reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;
	bt_hci_recv(dev, evt);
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

/* The command that the controller responds to only after 100 ms, if any */
static uint16_t slow_opcode;

static void slow_rsp_handler(struct k_work *work)
{
	struct net_buf *evt = NULL;

	ARG_UNUSED(work);

	generic_success(NULL, &evt, GENERIC_RP_SIZE, slow_opcode);
	bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), evt);
}

static K_WORK_DELAYABLE_DEFINE(slow_rsp_work, slow_rsp_handler);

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

	if (opcode == slow_opcode) {
		(void)k_work_schedule(&slow_rsp_work, K_MSEC(100));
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

	return 0;
}

static __maybe_unused int driver_close(const struct device *dev)
{
	ARG_UNUSED(dev);

	close_count++;

	/* A response that has not been delivered is lost with the transport */
	(void)k_work_cancel_delayable(&conn_update_rsp_work);

	return close_err;
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	uint8_t type = net_buf_pull_u8(buf);

	if (type != BT_HCI_H4_CMD) {
		data_count++;
		k_sem_give(&data_sem);

		if (data_err != 0) {
			/* The buffer stays with the caller */
			return data_err;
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

	close_err = 0;
	silent = false;
	data_err = 0;
	reset_rsp_delay = K_NO_WAIT;
	disconnect_rsp_delay = K_NO_WAIT;
	disconnect_status = BT_HCI_ERR_SUCCESS;
	if (!bt_is_ready()) {
		zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	}

	reset_count = 0U;
	disconnect_count = 0U;
	data_count = 0U;
	k_sem_reset(&data_sem);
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

static void connect_as_peripheral(void)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	const bt_addr_le_t peer = {
		.type = BT_ADDR_LE_RANDOM,
		.a.val = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0xc6U},
	};
	struct bt_hci_evt_le_conn_complete *evt;
	struct bt_hci_evt_le_meta_event *meta;
	struct net_buf *buf;

	zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U),
		   "Advertising failed to start");

	buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + sizeof(*evt));
	meta = net_buf_add(buf, sizeof(*meta));
	meta->subevent = BT_HCI_EVT_LE_CONN_COMPLETE;
	evt = net_buf_add(buf, sizeof(*evt));
	(void)memset(evt, 0, sizeof(*evt));
	evt->status = BT_HCI_ERR_SUCCESS;
	evt->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	evt->role = BT_HCI_ROLE_PERIPHERAL;
	bt_addr_le_copy(&evt->peer_addr, &peer);
	evt->interval = sys_cpu_to_le16(BT_GAP_INIT_CONN_INT_MIN);
	evt->supv_timeout = sys_cpu_to_le16(BT_GAP_MS_TO_CONN_TIMEOUT(4000U));
	bt_hci_recv(dev, buf);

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
#if defined(CONFIG_BT_PER_ADV_SYNC_TRANSFER_RECEIVER)
#define TEST_SYNC_HANDLE 0x0001U

static const struct bt_le_per_adv_sync_param sync_param = {
	.addr.type = BT_ADDR_LE_RANDOM,
	.addr.a.val = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0xc6U},
	.sid = 1U,
	.timeout = BT_GAP_PER_ADV_MAX_TIMEOUT,
};

static struct bt_le_per_adv_sync *app_sync;

/* What app_sync and the last synced callback had then */
static struct bt_le_per_adv_sync *synced_app_sync;
static struct bt_le_per_adv_sync *synced_sync;
static bool synced_recv_enabled;
static K_SEM_DEFINE(synced_sem, 0, 1);

static K_SEM_DEFINE(term_sem, 0, K_SEM_MAX_LIMIT);
static bool term_recreates;
static int term_recreate_err;

static void synced_cb(struct bt_le_per_adv_sync *sync, struct bt_le_per_adv_sync_synced_info *info)
{
	synced_sync = sync;
	synced_app_sync = app_sync;
	synced_recv_enabled = info->recv_enabled;
	k_sem_give(&synced_sem);
}

static void term_cb(struct bt_le_per_adv_sync *sync,
		    const struct bt_le_per_adv_sync_term_info *info)
{
	ARG_UNUSED(sync);
	ARG_UNUSED(info);

	if (term_recreates) {
		term_recreate_err = bt_le_per_adv_sync_create(&sync_param, &app_sync);
	}

	k_sem_give(&term_sem);
}

/* Send an LE event of the controller, with evt_len octets of parameters */
static void le_event(uint8_t subevent, const void *evt, size_t evt_len)
{
	struct bt_hci_evt_le_meta_event *meta;
	struct net_buf *buf;

	buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + evt_len);
	meta = net_buf_add(buf, sizeof(*meta));
	meta->subevent = subevent;
	net_buf_add_mem(buf, evt, evt_len);
	bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
}

static void sync_established(void)
{
	const struct bt_hci_evt_le_per_adv_sync_established evt = {
		.handle = sys_cpu_to_le16(TEST_SYNC_HANDLE),
		.sid = sync_param.sid,
		.adv_addr = sync_param.addr,
		.phy = BT_HCI_LE_PHY_1M,
		.interval = sys_cpu_to_le16(BT_HCI_LE_PER_ADV_INTERVAL_MIN),
	};

	le_event(BT_HCI_EVT_LE_PER_ADV_SYNC_ESTABLISHED, &evt, sizeof(evt));
	zassert_ok(k_sem_take(&synced_sem, K_SECONDS(1)), "The sync was not established");
}

static void sync_lost(void)
{
	const struct bt_hci_evt_le_per_adv_sync_lost evt = {
		.handle = sys_cpu_to_le16(TEST_SYNC_HANDLE),
	};

	le_event(BT_HCI_EVT_LE_PER_ADV_SYNC_LOST, &evt, sizeof(evt));
	zassert_ok(k_sem_take(&term_sem, K_SECONDS(1)), "The sync was not terminated");
}

static int app_create(void)
{
	return bt_le_per_adv_sync_create(&sync_param, &app_sync);
}

static int app_delete(void)
{
	return bt_le_per_adv_sync_delete(app_sync);
}

static int app_recv_disable(void)
{
	return bt_le_per_adv_sync_recv_disable(app_sync);
}

/* An application thread that makes one call. The test thread is cooperative, so
 * the application thread runs only while the test thread waits.
 */
static K_THREAD_STACK_DEFINE(sync_app_stack,
			     CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread app_thread;
static bool app_started;
static int app_err;

static void app_entry(void *p1, void *p2, void *p3)
{
	int (*call)(void) = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	app_err = call();
}

/* Return once the call waits */
static void app_start(int (*call)(void))
{
	app_err = -EINPROGRESS;
	app_started = true;
	k_thread_create(&app_thread, sync_app_stack, K_THREAD_STACK_SIZEOF(sync_app_stack),
			app_entry, call, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0,
			K_NO_WAIT);
	k_sleep(K_MSEC(10));
	zassert_equal(app_err, -EINPROGRESS, "The call has returned (%d)", app_err);
}

static int app_join(void)
{
	zassert_ok(k_thread_join(&app_thread, K_SECONDS(1)), "The call did not return");

	return app_err;
}

static void *per_adv_sync_setup(void)
{
	static struct bt_le_per_adv_sync_cb cb = {
		.synced = synced_cb,
		.term = term_cb,
	};

	zassert_ok(bt_le_per_adv_sync_cb_register(&cb), "Failed to register the callbacks");

	return NULL;
}

static void per_adv_sync_before(void *fixture)
{
	before(fixture);
	app_sync = NULL;
	term_recreates = false;
	k_sem_reset(&synced_sem);
	k_sem_reset(&term_sem);
}

/* bt_disable() ends the syncs, so each test starts without any */
static void per_adv_sync_after(void *fixture)
{
	ARG_UNUSED(fixture);

	slow_opcode = 0U;

	if (app_started) {
		k_thread_abort(&app_thread);
		app_started = false;
	}

	if (bt_is_ready()) {
		zassert_ok(bt_disable(), "Bluetooth disable failed");
	}
}

ZTEST_SUITE(bt_per_adv_sync, NULL, per_adv_sync_setup, per_adv_sync_before, per_adv_sync_after,
	    NULL);

/* bt_disable() deletes the sync that an application thread is creating. The call
 * returns once Bluetooth is enabled again. It leaves nothing behind that would
 * keep the next sync from being created.
 */
static ZTEST(bt_per_adv_sync, test_create_across_disable)
{
	int err;

	slow_opcode = BT_HCI_OP_LE_PER_ADV_CREATE_SYNC;
	app_start(app_create);

	/* The reset waits for the response to the command */
	zassert_ok(bt_disable(), "Bluetooth disable failed");
	slow_opcode = 0U;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_equal(app_err, -EINPROGRESS, "The call has returned (%d)", app_err);

	err = app_join();
	zexpect_equal(err, -ECANCELED, "Creating the first sync gave %d", err);

	err = app_create();
	zassert_ok(err, "Creating a sync after bt_enable() failed (%d)", err);
	sync_established();
}

/* The application waits for a command buffer to delete a sync, until Bluetooth has
 * been disabled and enabled again and a new sync has the same object.
 */
static ZTEST(bt_per_adv_sync, test_delete_waiting_for_buffer)
{
	struct bt_le_per_adv_sync *sync;
	struct net_buf *buf;
	sys_slist_t held;

	zassert_ok(app_create(), "Creating the sync failed");
	sync_established();

	sys_slist_init(&held);
	buf = bt_hci_cmd_alloc(K_NO_WAIT);
	while (buf != NULL) {
		net_buf_slist_put(&held, buf);
		buf = bt_hci_cmd_alloc(K_NO_WAIT);
	}

	app_start(app_delete);

	/* The first buffer goes to the application thread, which does not run yet */
	release_bufs(&held);

	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_ok(bt_le_per_adv_sync_create(&sync_param, &sync), "Creating a sync failed");
	sync_established();
	zassert_equal_ptr(sync, app_sync, "The new sync has another object");
	zassert_equal(app_err, -EINPROGRESS, "The call has returned (%d)", app_err);

	zexpect_ok(app_join(), "Deleting the old sync failed (%d)", app_err);
	zexpect_equal(k_sem_count_get(&term_sem), 0U, "The new sync was terminated");
}

/* A sync is lost while the command that disables its reports is under way. The
 * command still succeeds, as when the controller has given the handle to another
 * sync. A new sync in the same object keeps its reports.
 */
static ZTEST(bt_per_adv_sync, test_recv_disable_across_lost)
{
	struct bt_le_per_adv_sync *sync;
	int err;

	zassert_ok(app_create(), "Creating the sync failed");
	sync_established();

	slow_opcode = BT_HCI_OP_LE_SET_PER_ADV_RECV_ENABLE;
	app_start(app_recv_disable);
	sync_lost();

	/* This waits for the response to the command */
	zassert_true(k_work_delayable_is_pending(&slow_rsp_work), "The command is not under way");
	zassert_ok(bt_le_per_adv_sync_create(&sync_param, &sync), "Creating a sync failed");
	zassert_equal_ptr(sync, app_sync, "The new sync has another object");
	zassert_ok(app_join(), "Disabling the reports failed (%d)", app_err);
	slow_opcode = 0U;
	sync_established();

	err = bt_le_per_adv_sync_recv_enable(sync);
	zexpect_equal(err, -EALREADY, "Enabling the reports gave %d", err);
}

/* The synced callback finds the sync where the application wants it, also when it
 * runs before the call that creates the sync has returned.
 */
static ZTEST(bt_per_adv_sync, test_synced_before_create_returns)
{
	struct k_work_sync work_sync;

	slow_opcode = BT_HCI_OP_LE_PER_ADV_CREATE_SYNC;
	app_start(app_create);
	(void)k_work_flush_delayable(&slow_rsp_work, &work_sync);
	sync_established();

	zexpect_not_null(synced_app_sync, "The sync was not stored yet");
	zexpect_equal_ptr(synced_app_sync, synced_sync, "Another sync was stored");
	zexpect_ok(app_join(), "Creating the sync failed (%d)", app_err);
}

/* The term callback can create the sync again, with room for only one */
static ZTEST(bt_per_adv_sync, test_recreate_in_term_callback)
{
	BUILD_ASSERT(CONFIG_BT_PER_ADV_SYNC_MAX == 1);

	zassert_ok(app_create(), "Creating the sync failed");
	sync_established();

	term_recreates = true;
	sync_lost();
	zassert_ok(term_recreate_err, "Creating the sync again failed (%d)", term_recreate_err);
	sync_established();
	zexpect_equal_ptr(synced_sync, app_sync, "Another sync was established");
}

/* The reports of a sync that is transferred with the reports disabled can be
 * enabled. They are disabled by the default mode that the connection was created
 * with, which a later default does not change.
 */
static ZTEST(bt_per_adv_sync, test_past_recv_enable)
{
	const struct bt_le_per_adv_sync_transfer_param no_reports = {
		.timeout = BT_GAP_PER_ADV_MAX_TIMEOUT,
		.options = BT_LE_PER_ADV_SYNC_TRANSFER_OPT_REPORTING_INITIALLY_DISABLED,
	};
	const struct bt_le_per_adv_sync_transfer_param reports = {
		.timeout = BT_GAP_PER_ADV_MAX_TIMEOUT,
	};
	const struct bt_hci_evt_le_past_received evt = {
		.conn_handle = sys_cpu_to_le16(TEST_CONN_HANDLE),
		.sync_handle = sys_cpu_to_le16(TEST_SYNC_HANDLE),
		.adv_sid = sync_param.sid,
		.addr = sync_param.addr,
		.phy = BT_HCI_LE_PHY_1M,
		.interval = sys_cpu_to_le16(BT_HCI_LE_PER_ADV_INTERVAL_MIN),
	};
	int err;

	zassert_ok(bt_le_per_adv_sync_transfer_subscribe(NULL, &no_reports), "Subscribing failed");
	connect_as_peripheral();
	zassert_ok(bt_le_per_adv_sync_transfer_subscribe(NULL, &reports), "Subscribing failed");

	le_event(BT_HCI_EVT_LE_PAST_RECEIVED, &evt, sizeof(evt));
	zassert_ok(k_sem_take(&synced_sem, K_SECONDS(1)), "No sync was transferred");
	zexpect_false(synced_recv_enabled, "Reports are enabled for the transferred sync");

	err = bt_le_per_adv_sync_recv_enable(synced_sync);
	zexpect_ok(err, "Enabling the reports failed (%d)", err);

	bt_conn_drop(&test_conn);
}
#endif /* CONFIG_BT_PER_ADV_SYNC_TRANSFER_RECEIVER */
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
 * transport, so the command fails. The call must still return and release the
 * locks.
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
	zassert_equal(scan_stop_err, -EHOSTDOWN, "bt_le_scan_stop() gave %d (!= %d)", scan_stop_err,
		      -EHOSTDOWN);

	/* The scanner is usable after the next enable */
	reset_rsp_delay = K_NO_WAIT;
	zassert_ok(bt_enable(NULL), "Bluetooth init after a disable failed");
	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL), "Scanning failed to start");
	zassert_ok(bt_le_scan_stop(), "Scanning failed to stop");
}
#endif /* CONFIG_BT_OBSERVER */
