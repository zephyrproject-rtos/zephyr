/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "hci_fake.h"

#define DT_DRV_COMPAT zephyr_bt_hci_test

/* Return parameter length for commands without a handler. It is large enough for the return
 * parameters of any command that the Host sends, which are all zero.
 */
#define UNHANDLED_CMD_RP_SIZE 64U

/* Number of commands kept, which is enough for the commands of one test case */
#define CMD_LOG_SIZE 64U

/* Number of opcodes that can have a pending failure at the same time */
#define FAIL_SLOTS 4U

const bt_addr_t hci_fake_public_addr = {.val = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06}};

static struct k_spinlock lock;
static struct hci_fake_cmd cmd_log[CMD_LOG_SIZE];
static size_t cmd_log_len;
static bool cmd_log_overflow;

static struct {
	uint16_t opcode;
	uint8_t status;
} fails[FAIL_SLOTS];

static void evt_create(struct net_buf *buf, uint8_t evt, uint8_t len)
{
	struct bt_hci_evt_hdr *hdr;

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->evt = evt;
	hdr->len = len;
}

/* Creates a Command Complete event and returns its return parameters */
static void *cmd_complete(struct net_buf **evt, uint16_t opcode, uint8_t plen)
{
	struct bt_hci_evt_cmd_complete *cc;
	void *rp;

	*evt = bt_buf_get_evt(BT_HCI_EVT_CMD_COMPLETE, false, K_FOREVER);
	evt_create(*evt, BT_HCI_EVT_CMD_COMPLETE, sizeof(*cc) + plen);
	cc = net_buf_add(*evt, sizeof(*cc));
	cc->ncmd = 1U;
	cc->opcode = sys_cpu_to_le16(opcode);

	rp = net_buf_add(*evt, plen);
	(void)memset(rp, 0, plen);

	return rp;
}

static void cmd_status(struct net_buf **evt, uint16_t opcode, uint8_t status)
{
	struct bt_hci_evt_cmd_status *cs;

	*evt = bt_buf_get_evt(BT_HCI_EVT_CMD_STATUS, false, K_FOREVER);
	evt_create(*evt, BT_HCI_EVT_CMD_STATUS, sizeof(*cs));
	cs = net_buf_add(*evt, sizeof(*cs));
	cs->status = status;
	cs->ncmd = 1U;
	cs->opcode = sys_cpu_to_le16(opcode);
}

/* Commands that the Controller answers with a Command Status event */
static bool is_status_cmd(uint16_t opcode)
{
	return opcode == BT_HCI_OP_LE_EXT_CREATE_CONN;
}

static uint8_t fail_status_take(uint16_t opcode)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	uint8_t status = BT_HCI_ERR_SUCCESS;

	for (size_t i = 0U; i < ARRAY_SIZE(fails); i++) {
		if (fails[i].status != BT_HCI_ERR_SUCCESS && fails[i].opcode == opcode) {
			status = fails[i].status;
			fails[i].status = BT_HCI_ERR_SUCCESS;
			break;
		}
	}

	k_spin_unlock(&lock, key);

	return status;
}

/* Commands that do not fit are dropped and reported by the functions that read the log, so that
 * the initialization commands sent before the first reset cannot fail a test.
 */
static void cmd_log_add(uint16_t opcode, const struct net_buf *cmd)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	if (cmd_log_len < ARRAY_SIZE(cmd_log)) {
		cmd_log[cmd_log_len].opcode = opcode;
		cmd_log[cmd_log_len].len = (uint8_t)cmd->len;
		(void)memcpy(cmd_log[cmd_log_len].param, cmd->data, cmd->len);
		cmd_log_len++;
	} else {
		cmd_log_overflow = true;
	}

	k_spin_unlock(&lock, key);
}

static void cmd_log_check(void)
{
	zassert_false(cmd_log_overflow, "More than %zu commands since the last reset",
		      ARRAY_SIZE(cmd_log));
}

/* Builds the Command Complete event for a successful command */
static void cmd_success(const struct net_buf *cmd, uint16_t opcode, struct net_buf **evt)
{
	switch (opcode) {
	case BT_HCI_OP_READ_LOCAL_FEATURES: {
		struct bt_hci_rp_read_local_features *rp = cmd_complete(evt, opcode, sizeof(*rp));

		/* LE supported, and BR/EDR not supported */
		rp->features[4] = BIT(5) | BIT(6);
		break;
	}
	case BT_HCI_OP_READ_SUPPORTED_COMMANDS: {
		struct bt_hci_rp_read_supported_commands *rp =
			cmd_complete(evt, opcode, sizeof(*rp));

		(void)memset(rp->commands, 0xFF, sizeof(rp->commands));
		break;
	}
	case BT_HCI_OP_READ_BD_ADDR: {
		struct bt_hci_rp_read_bd_addr *rp = cmd_complete(evt, opcode, sizeof(*rp));

		bt_addr_copy(&rp->bdaddr, &hci_fake_public_addr);
		break;
	}
	case BT_HCI_OP_LE_READ_LOCAL_FEATURES: {
		struct bt_hci_rp_le_read_local_features *rp =
			cmd_complete(evt, opcode, sizeof(*rp));

		rp->features[BT_LE_FEAT_BIT_EXT_ADV / 8U] |= BIT(BT_LE_FEAT_BIT_EXT_ADV % 8U);
		rp->features[BT_LE_FEAT_BIT_DECISION_ADV_FILTER / 8U] |=
			BIT(BT_LE_FEAT_BIT_DECISION_ADV_FILTER % 8U);
		break;
	}
	case BT_HCI_OP_LE_READ_SUPP_STATES: {
		struct bt_hci_rp_le_read_supp_states *rp = cmd_complete(evt, opcode, sizeof(*rp));

		(void)memset(rp->le_states, 0xFF, sizeof(rp->le_states));
		break;
	}
	case BT_HCI_OP_LE_READ_BUFFER_SIZE: {
		struct bt_hci_rp_le_read_buffer_size *rp = cmd_complete(evt, opcode, sizeof(*rp));

		rp->le_max_len = sys_cpu_to_le16(BT_GAP_DATA_LEN_MAX);
		rp->le_max_num = 1U;
		break;
	}
	case BT_HCI_OP_LE_READ_MAX_ADV_DATA_LEN: {
		struct bt_hci_rp_le_read_max_adv_data_len *rp =
			cmd_complete(evt, opcode, sizeof(*rp));

		rp->max_adv_data_len = sys_cpu_to_le16(BT_GAP_ADV_MAX_EXT_ADV_DATA_LEN);
		break;
	}
	case BT_HCI_OP_LE_READ_NUM_ADV_SETS: {
		struct bt_hci_rp_le_read_num_adv_sets *rp = cmd_complete(evt, opcode, sizeof(*rp));

		rp->num_sets = CONFIG_BT_EXT_ADV_MAX_ADV_SET;
		break;
	}
	default:
		if (is_status_cmd(opcode)) {
			cmd_status(evt, opcode, BT_HCI_ERR_SUCCESS);
		} else {
			/* Status is the first return parameter and zero means success */
			(void)cmd_complete(evt, opcode, UNHANDLED_CMD_RP_SIZE);
		}
		break;
	}

	ARG_UNUSED(cmd);
}

static void cmd_handle(const struct device *dev, struct net_buf *cmd)
{
	struct net_buf *evt = NULL;
	struct bt_hci_cmd_hdr *hdr;
	uint16_t opcode;
	uint8_t status;

	hdr = net_buf_pull_mem(cmd, sizeof(*hdr));
	opcode = sys_le16_to_cpu(hdr->opcode);

	cmd_log_add(opcode, cmd);

	status = fail_status_take(opcode);
	if (status == BT_HCI_ERR_SUCCESS) {
		cmd_success(cmd, opcode, &evt);
	} else if (is_status_cmd(opcode)) {
		cmd_status(&evt, opcode, status);
	} else {
		struct bt_hci_evt_cc_status *rp = cmd_complete(&evt, opcode, sizeof(*rp));

		rp->status = status;
	}

	bt_hci_recv(dev, evt);
}

static int driver_open(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	uint8_t type = net_buf_pull_u8(buf);

	zassert_equal(type, BT_HCI_H4_CMD, "Unexpected buffer type %u", type);

	cmd_handle(dev, buf);
	net_buf_unref(buf);

	return 0;
}

static DEVICE_API(bt_hci, driver_api) = {
	.open = driver_open,
	.send = driver_send,
};

#define TEST_DEVICE_INIT(inst)                                                                     \
	static struct bt_hci_driver_data driver_data_##inst = {0};                                 \
	static const struct bt_hci_driver_config driver_config_##inst =                            \
		BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst);                                            \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &driver_data_##inst, &driver_config_##inst,        \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api)

DT_INST_FOREACH_STATUS_OKAY(TEST_DEVICE_INIT)

void hci_fake_bt_enable(void)
{
	static bool enabled;
	int err;

	if (enabled) {
		return;
	}

	err = bt_enable(NULL);
	zassert_ok(err, "Bluetooth init failed: %d", err);

	enabled = true;
}

void hci_fake_reset(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	cmd_log_len = 0U;
	cmd_log_overflow = false;
	(void)memset(fails, 0, sizeof(fails));

	k_spin_unlock(&lock, key);
}

size_t hci_fake_cmd_count(void)
{
	cmd_log_check();

	return cmd_log_len;
}

const struct hci_fake_cmd *hci_fake_cmd_get(size_t index)
{
	cmd_log_check();
	zassert_true(index < cmd_log_len, "No command at position %zu", index);

	return &cmd_log[index];
}

int hci_fake_cmd_find(uint16_t opcode, size_t from)
{
	cmd_log_check();

	for (size_t i = from; i < cmd_log_len; i++) {
		if (cmd_log[i].opcode == opcode) {
			return (int)i;
		}
	}

	return -1;
}

const struct hci_fake_cmd *hci_fake_cmd_last(uint16_t opcode)
{
	cmd_log_check();

	for (size_t i = cmd_log_len; i > 0U; i--) {
		if (cmd_log[i - 1U].opcode == opcode) {
			return &cmd_log[i - 1U];
		}
	}

	return NULL;
}

size_t hci_fake_cmd_count_opcode(uint16_t opcode)
{
	size_t count = 0U;

	cmd_log_check();

	for (size_t i = 0U; i < cmd_log_len; i++) {
		if (cmd_log[i].opcode == opcode) {
			count++;
		}
	}

	return count;
}

void hci_fake_fail_next(uint16_t opcode, uint8_t status)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	for (size_t i = 0U; i < ARRAY_SIZE(fails); i++) {
		if (fails[i].status == BT_HCI_ERR_SUCCESS) {
			fails[i].opcode = opcode;
			fails[i].status = status;
			k_spin_unlock(&lock, key);
			return;
		}
	}

	k_spin_unlock(&lock, key);
	zassert_unreachable("No free failure slot");
}
