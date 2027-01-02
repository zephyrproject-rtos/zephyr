/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#if defined(CONFIG_BT_PRIVACY)
#include <host/hci_core.h>
#include <host/id.h>
#include <host/keys.h>
#endif

#define DT_DRV_COMPAT zephyr_bt_hci_test

/* Large enough for the return parameters of initialization commands that are
 * irrelevant to these tests.
 */
#define GENERIC_RP_SIZE 64U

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

static void generic_success(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode)
{
	struct bt_hci_evt_cc_status *rp;

	ARG_UNUSED(buf);

	rp = cmd_complete(evt, len, opcode);
	(void)memset(rp, 0, len);
	rp->status = BT_HCI_ERR_SUCCESS;
}

static bool rand_failure;
static bool rand_failed;

static void le_rand(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode)
{
	struct bt_hci_rp_le_rand *rp;
	static uint8_t rand_value;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	if (rand_failure) {
		rand_failed = true;
		rp->status = BT_HCI_ERR_HW_FAILURE;
		return;
	}

	rp->status = BT_HCI_ERR_SUCCESS;

	for (size_t i = 0U; i < ARRAY_SIZE(rp->rand); i++) {
		rp->rand[i] = rand_value++;
	}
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

	/* Force the host to generate its own identity in the settings tests. */
	(void)memset(&rp->bdaddr, IS_ENABLED(CONFIG_BT_SETTINGS) ? 0 : 0x11, sizeof(rp->bdaddr));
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

static void le_read_buffer_size(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size *rp;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->le_max_len = sys_cpu_to_le16(27U);
	rp->le_max_num = 1U;
}

static void command_status(struct net_buf *buf, struct net_buf **evt, uint8_t len, uint16_t opcode)
{
	struct bt_hci_evt_cmd_status *cs;

	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	*evt = bt_buf_get_evt(BT_HCI_EVT_CMD_STATUS, false, K_FOREVER);
	evt_create(*evt, BT_HCI_EVT_CMD_STATUS, sizeof(*cs));
	cs = net_buf_add(*evt, sizeof(*cs));
	cs->status = BT_HCI_ERR_SUCCESS;
	cs->ncmd = 1U;
	cs->opcode = sys_cpu_to_le16(opcode);
}

/* Whether legacy advertising and scanning are enabled */
static bool adv_enabled;
static bool scan_enabled;

/* The address the Host set last with LE Set Random Address */
static bt_addr_t random_addr;

static void le_set_adv_enable(struct net_buf *buf, struct net_buf **evt, uint8_t len,
			      uint16_t opcode)
{
	const struct bt_hci_cp_le_set_adv_enable *cp = net_buf_pull_mem(buf, sizeof(*cp));

	adv_enabled = cp->enable != 0U;
	generic_success(buf, evt, len, opcode);
}

static void le_set_scan_enable(struct net_buf *buf, struct net_buf **evt, uint8_t len,
			       uint16_t opcode)
{
	const struct bt_hci_cp_le_set_scan_enable *cp = net_buf_pull_mem(buf, sizeof(*cp));

	scan_enabled = cp->enable != 0U;
	generic_success(buf, evt, len, opcode);
}

static void le_set_random_address(struct net_buf *buf, struct net_buf **evt, uint8_t len,
				  uint16_t opcode)
{
	const struct bt_hci_cp_le_set_random_address *cp = net_buf_pull_mem(buf, sizeof(*cp));
	struct bt_hci_evt_cc_status *rp;

	/* Core v6.3, Vol 4, Part E, 7.8.4 */
	if (adv_enabled || scan_enabled) {
		rp = cmd_complete(evt, len, opcode);
		rp->status = BT_HCI_ERR_CMD_DISALLOWED;
		return;
	}

	bt_addr_copy(&random_addr, &cp->bdaddr);
	generic_success(buf, evt, len, opcode);
}

static const struct cmd_handler cmds[] = {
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
	{
		BT_HCI_OP_LE_RAND,
		sizeof(struct bt_hci_rp_le_rand),
		le_rand,
	},
	{
		BT_HCI_OP_LE_CREATE_CONN,
		0U,
		command_status,
	},
	{
		BT_HCI_OP_LE_SET_RANDOM_ADDRESS,
		sizeof(struct bt_hci_evt_cc_status),
		le_set_random_address,
	},
	{
		BT_HCI_OP_LE_SET_ADV_ENABLE,
		sizeof(struct bt_hci_evt_cc_status),
		le_set_adv_enable,
	},
	{
		BT_HCI_OP_LE_SET_SCAN_ENABLE,
		sizeof(struct bt_hci_evt_cc_status),
		le_set_scan_enable,
	},
};

/* How long the Command Complete of LE Set Scan Parameters is held back when
 * hold_scan_param_rsp is set, so that a scan start spans the one-second RPA
 * timeout of the test.
 */
#define SCAN_PARAM_RSP_HOLD_MS 1500U

static bool hold_scan_param_rsp;
static const struct device *held_rsp_dev;
static struct net_buf *held_rsp;

static void held_rsp_deliver(struct k_work *work)
{
	ARG_UNUSED(work);

	bt_hci_recv(held_rsp_dev, held_rsp);
	held_rsp = NULL;
}

static K_WORK_DELAYABLE_DEFINE(held_rsp_work, held_rsp_deliver);

static void cmd_handle(const struct device *dev, struct net_buf *cmd)
{
	struct net_buf *evt = NULL;
	struct bt_hci_cmd_hdr *chdr;
	uint16_t opcode;

	chdr = net_buf_pull_mem(cmd, sizeof(*chdr));
	opcode = sys_le16_to_cpu(chdr->opcode);

	for (size_t i = 0U; i < ARRAY_SIZE(cmds); i++) {
		if (cmds[i].opcode == opcode) {
			cmds[i].handler(cmd, &evt, cmds[i].len, opcode);
			bt_hci_recv(dev, evt);
			return;
		}
	}

	generic_success(cmd, &evt, GENERIC_RP_SIZE, opcode);

	if (opcode == BT_HCI_OP_LE_SET_SCAN_PARAM && hold_scan_param_rsp) {
		int err;

		hold_scan_param_rsp = false;
		held_rsp_dev = dev;
		held_rsp = evt;
		/* Not from this thread: it sends commands with the Host lock held */
		err = k_work_schedule(&held_rsp_work, K_MSEC(SCAN_PARAM_RSP_HOLD_MS));
		zassert_equal(err, 1, "Failed to schedule the held response: %d", err);
		return;
	}

	bt_hci_recv(dev, evt);
}

/* What bt_hci_get_public_addr() returned the last time the transport was
 * opened, for the public-address channel test below.
 */
static bt_addr_t opened_with_addr;
static bool opened_with_public_addr;

static int driver_open(const struct device *dev)
{
	if (IS_ENABLED(CONFIG_BT_HCI_SET_PUBLIC_ADDR)) {
		const bt_addr_t *addr = bt_hci_get_public_addr(dev);

		opened_with_public_addr = !bt_addr_eq(addr, BT_ADDR_ANY);
		bt_addr_copy(&opened_with_addr, addr);
	}

	return 0;
}

static int driver_close(const struct device *dev)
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
	.close = driver_close,
	.send = driver_send,
};

#define TEST_DEVICE_INIT(inst)                                                                     \
	static struct bt_hci_driver_data driver_data_##inst = {0};                                 \
	static const struct bt_hci_driver_config driver_config_##inst =                            \
		BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst);                                            \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &driver_data_##inst, &driver_config_##inst,        \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api)

DT_INST_FOREACH_STATUS_OKAY(TEST_DEVICE_INIT)

#if defined(CONFIG_BT_SETTINGS)
ZTEST_SUITE(bt_id_settings, NULL, NULL, NULL, NULL, NULL);

static ZTEST(bt_id_settings, test_identity_persists)
{
	bt_addr_le_t addr;
	size_t count = 1U;

	zassert_ok(bt_enable(NULL), "Bluetooth init failed");
	zassert_ok(settings_delete("bt/id"), "Failed to clear the stored identity");
	zassert_ok(settings_load(), "Failed to load Bluetooth settings");
	bt_id_get(&addr, &count);
	zassert_equal(count, 1U, "Expected exactly one default identity");
	zassert_equal(addr.type, BT_ADDR_LE_RANDOM, "Generated identity is not random");
	zassert_ok(bt_disable(), "Bluetooth disable failed");

	if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
		/* Simulate a stored identity from firmware without privacy. */
		zassert_ok(settings_delete("bt/irk"), "Failed to clear the stored IRK");
	}

	bt_addr_le_t restored;

	zassert_ok(bt_enable(NULL), "Bluetooth re-init failed");
	zassert_ok(settings_load(), "Failed to reload Bluetooth settings");
	bt_id_get(&restored, &count);
	zassert_equal(count, 1U, "Expected exactly one restored identity");
	zassert_true(bt_addr_le_eq(&restored, &addr), "The restored identity address changed");

	zassert_ok(bt_disable(), "Bluetooth disable failed");

	if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
		const uint8_t zero_irk[BT_IRK_SIZE] = {0};
		uint8_t irk[BT_IRK_SIZE];

		zassert_equal(settings_load_one("bt/irk", irk, sizeof(irk)), sizeof(irk),
			      "Failed to read the regenerated IRK");
		zassert_false(util_memeq(irk, zero_irk, sizeof(irk)), "Regenerated IRK is zero");
	}
}
#else
static bt_addr_le_t test_addr(uint8_t value)
{
	bt_addr_le_t addr = {
		.type = BT_ADDR_LE_RANDOM,
		.a.val = {value, 0x22, 0x33, 0x44, 0x55, 0xC0},
	};

	return addr;
}

static size_t identity_count(void)
{
	size_t count = 0U;

	bt_id_get(NULL, &count);
	return count;
}

static void cleanup_secondary_identities(void)
{
	size_t count = identity_count();

	while (count > 1U) {
		const uint8_t id = (uint8_t)(count - 1U);
		int err;

		err = bt_id_delete(id);
		if (err == -EALREADY) {
			bt_addr_le_t addr = test_addr((uint8_t)(0x80U + id));

			/* Deleting the last identity shrinks the identity count, but an empty
			 * slot below it remains counted. Reclaim the slot before deleting it
			 * so cleanup can return to the default identity only.
			 */
			err = bt_id_reset(id, &addr, NULL);
			zassert_equal(err, id, "Failed to restore empty identity %u", id);
			err = bt_id_delete(id);
		}

		zassert_ok(err, "Failed to delete identity %u: %d", id, err);
		count = identity_count();
	}
}

static void *id_setup(void)
{
	if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
		bt_addr_le_t addr = test_addr(0x10U);
		uint8_t irk[BT_IRK_SIZE] = {1U};

		zassert_equal(bt_id_create(&addr, irk), BT_ID_DEFAULT,
			      "Failed to create the identity before enabling Bluetooth");
		zassert_equal(bt_id_reset_irk(BT_ID_DEFAULT, NULL), -EAGAIN,
			      "IRK reset was allowed before the stack was ready");
	}

	int err;

	err = bt_enable(NULL);
	zassert_ok(err, "Bluetooth init failed: %d", err);
	zassert_equal(identity_count(), 1U, "Expected exactly one default identity");

	return NULL;
}

static void id_before(void *fixture)
{
	ARG_UNUSED(fixture);

	cleanup_secondary_identities();
}

static void id_after(void *fixture)
{
	ARG_UNUSED(fixture);

	cleanup_secondary_identities();
}

ZTEST_SUITE(bt_id_public_api, NULL, id_setup, id_before, id_after, NULL);

ZTEST(bt_id_public_api, test_create_generated_addresses)
{
	bt_addr_le_t generated_addr = *BT_ADDR_LE_ANY;
	bt_addr_le_t addrs[CONFIG_BT_ID_MAX];
	size_t count = ARRAY_SIZE(addrs);
	int id1;
	int id2;

	id1 = bt_id_create(NULL, NULL);
	zassert_equal(id1, 1, "Generated identity got id %d", id1);

	id2 = bt_id_create(&generated_addr, NULL);
	zassert_equal(id2, 2, "Generated identity with output address got id %d", id2);
	zassert_equal(generated_addr.type, BT_ADDR_LE_RANDOM,
		      "Generated identity address is not random");
	zassert_true(BT_ADDR_IS_STATIC(&generated_addr.a),
		     "Generated identity address is not static random");

	bt_id_get(addrs, &count);
	zassert_equal(count, 3U, "Unexpected identity count after generated identities");
	zassert_equal(addrs[id1].type, BT_ADDR_LE_RANDOM,
		      "NULL-address identity is not random");
	zassert_true(BT_ADDR_IS_STATIC(&addrs[id1].a),
		     "NULL-address identity is not static random");
	zassert_mem_equal(&addrs[id2], &generated_addr, sizeof(generated_addr),
			  "Generated address was not copied back to the caller");
	zassert_false(bt_addr_le_eq(&addrs[BT_ID_DEFAULT], &addrs[id1]),
		      "Generated identity duplicates the default identity");
	zassert_false(bt_addr_le_eq(&addrs[BT_ID_DEFAULT], &addrs[id2]),
		      "Generated identity duplicates the default identity");
	zassert_false(bt_addr_le_eq(&addrs[id1], &addrs[id2]),
		      "Generated identities have duplicate addresses");
}

ZTEST(bt_id_public_api, test_create_errors_and_capacity)
{
	bt_addr_le_t invalid_addr = test_addr(1U);
	bt_addr_le_t addr1 = test_addr(2U);
	bt_addr_le_t addr2 = test_addr(3U);
	bt_addr_le_t addr3 = test_addr(4U);
	bt_addr_le_t addr4 = test_addr(5U);
	bt_addr_le_t public_addr = test_addr(6U);
	uint8_t irk[BT_IRK_SIZE] = {1U};
	int err;
	int id;

	invalid_addr.a.val[5] = 0x40U;
	public_addr.type = BT_ADDR_LE_PUBLIC;
	zassert_equal(bt_id_create(&invalid_addr, NULL), -EINVAL,
		      "Non-static random identity address was accepted");
	err = bt_id_create(&public_addr, NULL);
	/* The same condition the Host applies: a public identity is taken when
	 * the controller can be given one.
	 */
	if (IS_ENABLED(CONFIG_BT_HCI_SET_PUBLIC_ADDR) || IS_ENABLED(CONFIG_BT_HCI_VS)) {
		zassert_equal(err, -EALREADY,
			      "Public identity address after the default identity gave %d (!= %d)",
			      err, -EALREADY);
	} else {
		zassert_equal(err, -EINVAL,
			      "Public identity address without controller support gave %d (!= %d)",
			      err, -EINVAL);
	}

	if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
		zassert_equal(bt_id_create(&addr1, irk), 1, "IRK was not accepted");
	} else {
		zassert_equal(bt_id_create(&addr1, irk), -EINVAL,
			      "IRK was accepted while privacy is disabled");
	}

	if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
		id = 1;
	} else {
		id = bt_id_create(&addr1, NULL);
		zassert_equal(id, 1, "First secondary identity got id %d", id);
	}
	zassert_equal(bt_id_create(&addr1, NULL), -EALREADY,
		      "Duplicate identity address was accepted");

	id = bt_id_create(&addr2, NULL);
	zassert_equal(id, 2, "Second secondary identity got id %d", id);
	id = bt_id_create(&addr3, NULL);
	zassert_equal(id, 3, "Third secondary identity got id %d", id);

	zassert_equal(bt_id_create(&addr4, NULL), -ENOMEM,
		      "Identity was created after the identity pool was full");
	zassert_equal(identity_count(), CONFIG_BT_ID_MAX, "Unexpected identity count");
}

ZTEST(bt_id_public_api, test_reset_errors_and_updates_identity)
{
	bt_addr_le_t invalid_addr = test_addr(1U);
	bt_addr_le_t addr1 = test_addr(2U);
	bt_addr_le_t addr2 = test_addr(3U);
	bt_addr_le_t addr3 = test_addr(4U);
	bt_addr_le_t addrs[CONFIG_BT_ID_MAX];
	uint8_t irk[BT_IRK_SIZE] = {1U};
	size_t count = ARRAY_SIZE(addrs);
	uint8_t first_unused_id;
	int id1;
	int id2;

	id1 = bt_id_create(&addr1, NULL);
	id2 = bt_id_create(&addr2, NULL);
	zassert_equal(id1, 1, "Unexpected first secondary identity id");
	zassert_equal(id2, 2, "Unexpected second secondary identity id");
	first_unused_id = (uint8_t)identity_count();

	invalid_addr.a.val[5] = 0x40U;
	zassert_equal(bt_id_reset((uint8_t)id1, &invalid_addr, NULL), -EINVAL,
		      "Non-static random reset address was accepted");
	if (!IS_ENABLED(CONFIG_BT_PRIVACY)) {
		zassert_equal(bt_id_reset((uint8_t)id1, &addr3, irk), -EINVAL,
			      "IRK was accepted while privacy is disabled");
	}
	zassert_equal(bt_id_reset(BT_ID_DEFAULT, &addr3, NULL), -EINVAL,
		      "Default identity was reset");
	zassert_equal(bt_id_reset(first_unused_id, &addr3, NULL), -EINVAL,
		      "First unused identity handle was reset");
	zassert_equal(bt_id_reset((uint8_t)id1, &addr2, NULL), -EALREADY,
		      "Identity was reset to an address already in use");

	zassert_equal(bt_id_reset((uint8_t)id1, &addr3, NULL), id1,
		      "Valid identity reset failed");
	bt_id_get(addrs, &count);
	zassert_equal(count, 3U, "Unexpected identity count after reset");
	zassert_mem_equal(&addrs[id1], &addr3, sizeof(addr3), "Identity address was not updated");
}

ZTEST(bt_id_public_api, test_delete_errors_and_empty_slot)
{
	bt_addr_le_t addr1 = test_addr(2U);
	bt_addr_le_t addr2 = test_addr(3U);
	bt_addr_le_t addr3 = test_addr(4U);
	bt_addr_le_t addrs[CONFIG_BT_ID_MAX];
	size_t count = ARRAY_SIZE(addrs);
	uint8_t first_unused_id;
	int id1;
	int id2;

	id1 = bt_id_create(&addr1, NULL);
	id2 = bt_id_create(&addr2, NULL);
	zassert_equal(id1, 1, "Unexpected first secondary identity id");
	zassert_equal(id2, 2, "Unexpected second secondary identity id");
	first_unused_id = (uint8_t)identity_count();

	zassert_equal(bt_id_delete(BT_ID_DEFAULT), -EINVAL, "Default identity was deleted");
	zassert_equal(bt_id_delete(first_unused_id), -EINVAL,
		      "First unused identity handle was deleted");

	zassert_ok(bt_id_delete((uint8_t)id1), "Failed to delete non-tail identity");
	zassert_equal(identity_count(), 3U, "Deleting a non-tail identity changed identity count");
	zassert_equal(bt_id_delete((uint8_t)id1), -EALREADY,
		      "Deleting an empty identity slot did not return -EALREADY");

	zassert_equal(bt_id_reset((uint8_t)id1, &addr3, NULL), id1,
		      "Failed to reclaim deleted identity slot");
	bt_id_get(addrs, &count);
	zassert_equal(count, 3U, "Reclaiming an identity changed identity count");
	zassert_mem_equal(&addrs[id1], &addr3, sizeof(addr3),
			  "Reclaimed identity address was not updated");

	zassert_ok(bt_id_delete((uint8_t)id2), "Failed to delete tail identity");
	zassert_equal(identity_count(), 2U,
		      "Deleting the tail identity did not shrink identity count");
}

ZTEST(bt_id_public_api, test_oob_rejects_invalid_identity)
{
	bt_addr_le_t addr1 = test_addr(2U);
	bt_addr_le_t addr2 = test_addr(3U);
	struct bt_le_oob oob = {0};
	uint8_t first_unused_id = (uint8_t)identity_count();
	int id1;
	int id2;

	zassert_equal(bt_le_oob_get_local(first_unused_id, &oob), -EINVAL,
		      "First unused identity handle was accepted for OOB lookup");

	id1 = bt_id_create(&addr1, NULL);
	id2 = bt_id_create(&addr2, NULL);
	zassert_equal(id1, 1, "Unexpected first secondary identity id");
	zassert_equal(id2, 2, "Unexpected second secondary identity id");

	zassert_ok(bt_id_delete((uint8_t)id1), "Failed to delete non-tail identity");
	zassert_equal(bt_le_oob_get_local((uint8_t)id1, &oob), -EINVAL,
		      "Deleted identity handle was accepted for OOB lookup");
}

#if defined(CONFIG_BT_PRIVACY)
#if defined(CONFIG_BT_RPA_TIMEOUT_DYNAMIC)
static ZTEST(bt_id_public_api, test_rpa_age_survives_timeout_change)
{
	struct bt_le_oob oob = {0};

	/* Generates a new RPA and schedules its rotation. */
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &oob), "Failed to get a new RPA");
	zassert_true(bt_id_rpa_is_new(), "A just generated RPA is not new");

	(void)k_sleep(K_MSEC(BT_ID_RPA_NEW_TIME_MS * 2U));
	zassert_false(bt_id_rpa_is_new(), "An RPA past its new time is new");

	zassert_ok(bt_le_set_rpa_timeout(CONFIG_BT_RPA_TIMEOUT / 2U),
		   "Failed to shorten the RPA timeout");
	zassert_false(bt_id_rpa_is_new(), "Shortening the RPA timeout made the RPA new");

	/* The next RPA is scheduled with the shorter timeout. */
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &oob), "Failed to get a new RPA");
	zassert_true(bt_id_rpa_is_new(), "A just generated RPA is not new");
	(void)k_sleep(K_MSEC(BT_ID_RPA_NEW_TIME_MS * 2U));
	zassert_false(bt_id_rpa_is_new(), "An RPA past its new time is new");

	zassert_ok(bt_le_set_rpa_timeout(CONFIG_BT_RPA_TIMEOUT),
		   "Failed to restore the RPA timeout");
}
#endif /* defined(CONFIG_BT_RPA_TIMEOUT_DYNAMIC) */

static bool is_zero_irk(const uint8_t *irk)
{
	for (size_t i = 0U; i < BT_IRK_SIZE; i++) {
		if (irk[i] != 0U) {
			return false;
		}
	}

	return true;
}

static ZTEST(bt_id_public_api, test_reset_irk_updates_key)
{
	bt_addr_le_t before;
	bt_addr_le_t after;
	struct bt_le_oob old_oob = {0};
	struct bt_le_oob new_oob = {0};
	uint8_t old_irk[BT_IRK_SIZE] = {1U};
	const uint8_t expected_irk[BT_IRK_SIZE] = {2U};
	uint8_t supplied_irk[BT_IRK_SIZE] = {2U};
	uint8_t generated_irk[BT_IRK_SIZE] = {0};
	size_t count = 1U;

	bt_id_get(&before, &count);
	zassert_equal(count, 1U, "Unexpected identity count");

	zassert_ok(bt_id_reset_irk(BT_ID_DEFAULT, old_irk), "Failed to set the old IRK");
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &old_oob), "Failed to get the old RPA");
	zassert_true(bt_addr_le_is_rpa(&old_oob.addr), "The old address is not an RPA");
	zassert_true(bt_addr_matches_irk(&old_oob.addr.a, old_irk),
		     "The old RPA does not match the old IRK");

	zassert_ok(bt_id_reset_irk(BT_ID_DEFAULT, supplied_irk), "Failed to set the supplied IRK");
	zassert_mem_equal(supplied_irk, expected_irk, sizeof(supplied_irk),
			  "The supplied IRK was modified");

	count = 1U;
	bt_id_get(&after, &count);
	zassert_equal(count, 1U, "Unexpected identity count after IRK reset");
	zassert_mem_equal(&before, &after, sizeof(before), "Identity address changed");

	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &new_oob), "Failed to get the new RPA");
	zassert_true(bt_addr_le_is_rpa(&new_oob.addr), "The new address is not an RPA");
	zassert_true(bt_addr_matches_irk(&new_oob.addr.a, supplied_irk),
		     "The new RPA does not match the supplied IRK");
	zassert_false(bt_addr_matches_irk(&new_oob.addr.a, old_irk),
		      "The new RPA still matches the old IRK");
	zassert_false(bt_addr_le_eq(&old_oob.addr, &new_oob.addr),
		      "The RPA did not change after the IRK reset");

	zassert_ok(bt_id_reset_irk(BT_ID_DEFAULT, generated_irk), "Failed to generate a new IRK");
	zassert_false(is_zero_irk(generated_irk), "Generated IRK is all zeroes");
}

#if defined(CONFIG_BT_RPA_SHARING)
static ZTEST(bt_id_public_api, test_reset_irk_invalidates_cached_rpa)
{
	struct bt_le_ext_adv *adv;
	struct bt_le_ext_adv_info info;
	bt_addr_le_t old_rpa;
	bt_addr_le_t new_rpa;
	uint8_t old_irk[BT_IRK_SIZE] = {1U};
	uint8_t new_irk[BT_IRK_SIZE] = {2U};
	int err;

	zassert_ok(bt_id_reset_irk(BT_ID_DEFAULT, old_irk), "Failed to set the old IRK");

	err = bt_le_ext_adv_create(BT_LE_EXT_ADV_NCONN, NULL, &adv);
	zassert_ok(err, "Failed to create the old advertising set");
	err = bt_le_ext_adv_get_info(adv, &info);
	zassert_ok(err, "Failed to get the old advertising set info");
	bt_addr_le_copy(&old_rpa, info.addr);
	zassert_true(bt_addr_matches_irk(&old_rpa.a, old_irk),
		     "The cached RPA does not match the old IRK");
	zassert_ok(bt_le_ext_adv_delete(adv), "Failed to delete the old advertising set");

	zassert_ok(bt_id_reset_irk(BT_ID_DEFAULT, new_irk), "Failed to set the new IRK");
	err = bt_le_ext_adv_create(BT_LE_EXT_ADV_NCONN, NULL, &adv);
	zassert_ok(err, "Failed to create the new advertising set");
	err = bt_le_ext_adv_get_info(adv, &info);
	zassert_ok(err, "Failed to get the new advertising set info");
	bt_addr_le_copy(&new_rpa, info.addr);
	zassert_true(bt_addr_matches_irk(&new_rpa.a, new_irk),
		     "The refreshed cached RPA does not match the new IRK");
	zassert_false(bt_addr_matches_irk(&new_rpa.a, old_irk),
		      "The refreshed cached RPA still matches the old IRK");
	zassert_false(bt_addr_le_eq(&old_rpa, &new_rpa),
		      "The cached RPA did not change after the IRK reset");
	zassert_ok(bt_le_ext_adv_delete(adv), "Failed to delete the new advertising set");
}
#endif /* defined(CONFIG_BT_RPA_SHARING) */

static ZTEST(bt_id_public_api, test_reset_irk_rejects_random_failure)
{
	uint8_t supplied_irk[BT_IRK_SIZE] = {1U};
	uint8_t failed_irk[BT_IRK_SIZE] = {0};
	int err;

	zassert_ok(bt_id_reset_irk(BT_ID_DEFAULT, supplied_irk), "Failed to set the supplied IRK");

	rand_failure = true;
	err = bt_id_reset_irk(BT_ID_DEFAULT, failed_irk);
	rand_failure = false;

	zassert_equal(err, -EIO, "Unexpected error from random IRK generation: %d", err);
	zassert_true(is_zero_irk(failed_irk), "Failed IRK output buffer was modified");
}

#if defined(CONFIG_BT_SMP)
static ZTEST(bt_id_public_api, test_reset_irk_rejects_bond)
{
	bt_addr_le_t remote = test_addr(0x42U);
	struct bt_keys *keys;

	keys = bt_keys_get_type(BT_KEYS_IRK, BT_ID_DEFAULT, &remote);
	zassert_not_null(keys, "Failed to create a test bond");
	zassert_equal(bt_id_reset_irk(BT_ID_DEFAULT, NULL), -ENOTEMPTY,
		      "IRK reset succeeded while a bond existed");
	zassert_ok(bt_unpair(BT_ID_DEFAULT, NULL), "Failed to remove the test bond");
	zassert_ok(bt_id_reset_irk(BT_ID_DEFAULT, NULL), "Failed to reset IRK after unpair");
}
#endif

static ZTEST(bt_id_public_api, test_reset_irk_rejects_empty_slot)
{
	bt_addr_le_t addr1 = test_addr(0x44U);
	bt_addr_le_t addr2 = test_addr(0x45U);
	int id1;
	int id2;

	id1 = bt_id_create(&addr1, NULL);
	id2 = bt_id_create(&addr2, NULL);
	zassert_equal(id1, 1, "Unexpected first secondary identity id");
	zassert_equal(id2, 2, "Unexpected second secondary identity id");

	zassert_ok(bt_id_delete((uint8_t)id1), "Failed to delete non-tail identity");
	zassert_equal(bt_id_reset_irk((uint8_t)id1, NULL), -EALREADY,
		      "IRK reset was allowed for an empty identity slot");
}

static ZTEST(bt_id_public_api, test_reset_irk_rejects_active_roles)
{
	int err;

	if (IS_ENABLED(CONFIG_BT_BROADCASTER)) {
		bt_addr_le_t secondary_addr = test_addr(0x46U);
		int secondary_id;

		secondary_id = bt_id_create(&secondary_addr, NULL);
		zassert_equal(secondary_id, 1, "Failed to create secondary identity");

		err = bt_le_adv_start(BT_LE_ADV_NCONN, NULL, 0U, NULL, 0U);
		zassert_ok(err, "Failed to start advertising");
		zassert_equal(bt_id_reset_irk(BT_ID_DEFAULT, NULL), -EBUSY,
			      "IRK reset was allowed while advertising");
		zassert_equal(bt_id_reset_irk((uint8_t)secondary_id, NULL), -EBUSY,
			      "Secondary IRK reset was allowed while advertising");
		zassert_ok(bt_le_adv_stop(), "Failed to stop advertising");
	}

	if (IS_ENABLED(CONFIG_BT_OBSERVER)) {
		err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
		zassert_ok(err, "Failed to start scanning");
		zassert_equal(bt_id_reset_irk(BT_ID_DEFAULT, NULL), -EBUSY,
			      "IRK reset was allowed while scanning");
		zassert_ok(bt_le_scan_stop(), "Failed to stop scanning");
	}

	if (IS_ENABLED(CONFIG_BT_CENTRAL)) {
		bt_addr_le_t remote = test_addr(0x43U);
		struct bt_conn *conn = NULL;

		err = bt_conn_le_create(&remote, BT_CONN_LE_CREATE_CONN,
					BT_LE_CONN_PARAM_DEFAULT, &conn);
		zassert_ok(err, "Failed to start initiating");
		zassert_equal(bt_id_reset_irk(BT_ID_DEFAULT, NULL), -EBUSY,
			      "IRK reset was allowed while initiating");
		zassert_ok(bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN),
			   "Failed to cancel initiating");
		bt_conn_unref(conn);
	}

	err = bt_id_reset_irk(BT_ID_DEFAULT, NULL);
	zassert_ok(err, "IRK reset failed after active roles stopped");
}

#if defined(CONFIG_BT_OBSERVER)
static ZTEST(bt_id_public_api, test_reset_irk_keeps_scanner_rpa)
{
	bt_addr_le_t addr = test_addr(0x49U);
	bool rpa_valid;
	int err;
	int id;

	id = bt_id_create(&addr, NULL);
	zassert_true(id > 0, "Failed to create a secondary identity: %d", id);

	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL), "Failed to start scanning");
	err = bt_id_reset_irk((uint8_t)id, NULL);
	rpa_valid = atomic_test_bit(bt_dev.flags, BT_DEV_RPA_VALID);
	zassert_ok(bt_le_scan_stop(), "Failed to stop scanning");

	zassert_ok(err, "Secondary IRK reset failed while scanning: %d", err);
	zassert_true(rpa_valid, "The secondary IRK reset invalidated the scanner's RPA");
}
#endif /* defined(CONFIG_BT_OBSERVER) */

#if defined(CONFIG_BT_BROADCASTER) &&                                                              \
	(!defined(CONFIG_BT_EXT_ADV) || defined(CONFIG_BT_EXT_ADV_LEGACY_SUPPORT))
/* The test controller has no extended advertising, so this is the legacy advertiser */
#define NRPA_ADV_PARAM                                                                             \
	BT_LE_ADV_PARAM(BT_LE_ADV_OPT_USE_NRPA, BT_GAP_ADV_FAST_INT_MIN_2,                         \
			BT_GAP_ADV_FAST_INT_MAX_2, NULL)

#if defined(CONFIG_BT_RPA_TIMEOUT_DYNAMIC)
static ZTEST(bt_id_public_api, test_nrpa_adv_keeps_nrpa_on_rotation)
{
	struct bt_le_oob oob;
	bt_addr_t rotated;
	bt_addr_t nrpa;

	zassert_ok(bt_le_set_rpa_timeout(1U), "Failed to set the RPA timeout");
	/* Start a new RPA period, which uses the new timeout */
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &oob), "Failed to get the local address");

	zassert_ok(bt_le_adv_start(NRPA_ADV_PARAM, NULL, 0U, NULL, 0U),
		   "Failed to start advertising");
	bt_addr_copy(&nrpa, &random_addr);
	zassert_true(BT_ADDR_IS_NRPA(&nrpa), "The advertiser does not use an NRPA");

	k_sleep(K_MSEC(1500));
	bt_addr_copy(&rotated, &random_addr);

	zassert_ok(bt_le_adv_stop(), "Failed to stop advertising");
	zassert_ok(bt_le_set_rpa_timeout(CONFIG_BT_RPA_TIMEOUT),
		   "Failed to restore the RPA timeout");

	zassert_true(BT_ADDR_IS_NRPA(&rotated), "The advertiser no longer uses an NRPA");
	zassert_false(bt_addr_eq(&rotated, &nrpa), "The NRPA was not rotated");
}

#if defined(CONFIG_BT_OBSERVER)
static ZTEST(bt_id_public_api, test_nrpa_adv_shares_nrpa_with_scanner)
{
	struct bt_le_oob oob;
	bt_addr_t scan_addr;
	bt_addr_t rotated;
	bt_addr_t nrpa;
	int passive_err;
	int active_err;
	bool scanning;

	zassert_ok(bt_le_set_rpa_timeout(1U), "Failed to set the RPA timeout");
	/* Start a new RPA period, which uses the new timeout */
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &oob), "Failed to get the local address");

	zassert_ok(bt_le_adv_start(NRPA_ADV_PARAM, NULL, 0U, NULL, 0U),
		   "Failed to start advertising");
	bt_addr_copy(&nrpa, &random_addr);

	passive_err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (passive_err == 0) {
		(void)bt_le_scan_stop();
	}
	active_err = bt_le_scan_start(BT_LE_SCAN_ACTIVE, NULL);
	bt_addr_copy(&scan_addr, &random_addr);

	k_sleep(K_MSEC(1500));
	bt_addr_copy(&rotated, &random_addr);
	scanning = scan_enabled;

	if (active_err == 0) {
		(void)bt_le_scan_stop();
	}
	zassert_ok(bt_le_adv_stop(), "Failed to stop advertising");
	zassert_ok(bt_le_set_rpa_timeout(CONFIG_BT_RPA_TIMEOUT),
		   "Failed to restore the RPA timeout");

	zassert_ok(passive_err, "Passive scanning failed next to the advertiser");
	zassert_ok(active_err, "Active scanning failed next to the advertiser");
	zassert_true(bt_addr_eq(&scan_addr, &nrpa), "The scanner replaced the advertiser's NRPA");
	zassert_true(BT_ADDR_IS_NRPA(&rotated), "The shared address is no longer an NRPA");
	zassert_false(bt_addr_eq(&rotated, &nrpa), "The NRPA was not rotated");
	zassert_true(scanning, "The scanner was not enabled again after the rotation");
}
#endif /* defined(CONFIG_BT_OBSERVER) */
#endif /* defined(CONFIG_BT_RPA_TIMEOUT_DYNAMIC) */

#if defined(CONFIG_BT_CENTRAL)
static ZTEST(bt_id_public_api, test_nrpa_adv_rejects_conn_create)
{
	bt_addr_le_t remote = test_addr(0x47U);
	struct bt_conn *conn = NULL;
	int err;

	zassert_ok(bt_le_adv_start(NRPA_ADV_PARAM, NULL, 0U, NULL, 0U),
		   "Failed to start advertising");

	err = bt_conn_le_create(&remote, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &conn);
	if (conn != NULL) {
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(conn);
	}

	zassert_ok(bt_le_adv_stop(), "Failed to stop advertising");
	zassert_equal(err, -EINVAL, "Creating a connection next to the advertiser gave %d", err);
}
#endif /* defined(CONFIG_BT_CENTRAL) */

static ZTEST(bt_id_public_api, test_nrpa_adv_rejects_oob_get_local)
{
	struct bt_le_oob oob;
	int err;

	zassert_ok(bt_le_adv_start(NRPA_ADV_PARAM, NULL, 0U, NULL, 0U),
		   "Failed to start advertising");
	err = bt_le_oob_get_local(BT_ID_DEFAULT, &oob);
	zassert_ok(bt_le_adv_stop(), "Failed to stop advertising");

	zassert_equal(err, -EINVAL, "Getting OOB data next to the advertiser gave %d", err);
}

#if defined(CONFIG_BT_CENTRAL) && defined(CONFIG_BT_SMP)
static ZTEST(bt_id_public_api, test_nrpa_adv_rejects_conn_create_with_host_resolving)
{
	bt_addr_le_t remote = test_addr(0x48U);
	struct bt_conn *conn = NULL;
	struct bt_keys *keys;
	int unpair_err;
	int stop_err;
	int err;

	/* The test controller has no resolving list, so the bond makes
	 * bt_conn_le_create() resolve the peer's address in the Host.
	 */
	keys = bt_keys_get_type(BT_KEYS_IRK, BT_ID_DEFAULT, &remote);
	zassert_not_null(keys, "Failed to create a test bond");
	bt_id_add(keys);

	zassert_ok(bt_le_adv_start(NRPA_ADV_PARAM, NULL, 0U, NULL, 0U),
		   "Failed to start advertising");

	err = bt_conn_le_create(&remote, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &conn);
	if (conn != NULL) {
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(conn);
	}

	stop_err = bt_le_adv_stop();
	unpair_err = bt_unpair(BT_ID_DEFAULT, NULL);

	zassert_equal(err, -EINVAL, "Creating a connection next to the advertiser gave %d", err);
	zassert_ok(stop_err, "Failed to stop advertising");
	zassert_ok(unpair_err, "Failed to remove the test bond");
}

/* A connection that waits for its peer to show up in the scan keeps the
 * scanner running. Giving it up leaves the scanner with no reason to run.
 */
static ZTEST(bt_id_public_api, test_conn_create_disconnect_stops_scan)
{
	bt_addr_le_t remote = test_addr(0x49U);
	struct bt_conn *conn = NULL;
	struct bt_keys *keys;
	bool still_scanning;
	int unpair_err;
	int err;

	/* As above: the bond makes the Host resolve the peer's address */
	keys = bt_keys_get_type(BT_KEYS_IRK, BT_ID_DEFAULT, &remote);
	zassert_not_null(keys, "Failed to create a test bond");
	bt_id_add(keys);

	err = bt_conn_le_create(&remote, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &conn);
	zassert_ok(err, "Creating the connection gave %d", err);
	zassert_true(scan_enabled, "The scanner was not started for the connection");

	err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	bt_conn_unref(conn);
	still_scanning = scan_enabled;

	unpair_err = bt_unpair(BT_ID_DEFAULT, NULL);

	zassert_ok(err, "Giving up the connection gave %d", err);
	zassert_false(still_scanning, "The scanner kept running for a connection that is gone");
	zassert_ok(unpair_err, "Failed to remove the test bond");
}
#endif /* defined(CONFIG_BT_CENTRAL) && defined(CONFIG_BT_SMP) */

static ZTEST(bt_id_public_api, test_identity_adv_starts_no_rpa_timer)
{
	struct bt_le_adv_param param = {
		.id = BT_ID_DEFAULT,
		.options = BT_LE_ADV_OPT_NONE,
		.interval_min = BT_GAP_ADV_FAST_INT_MIN_2,
		.interval_max = BT_GAP_ADV_FAST_INT_MAX_2,
	};
	struct k_work_sync sync;
	bool timer_pending;

	/* An advertiser with a private address leaves BT_ADV_USE_IDENTITY clear */
	zassert_ok(bt_le_adv_start(&param, NULL, 0U, NULL, 0U), "Failed to start advertising");
	zassert_ok(bt_le_adv_stop(), "Failed to stop advertising");
	(void)k_work_cancel_delayable_sync(&bt_dev.rpa_update, &sync);

	param.options = BT_LE_ADV_OPT_USE_IDENTITY;
	zassert_ok(bt_le_adv_start(&param, NULL, 0U, NULL, 0U), "Failed to start advertising");
	timer_pending = k_work_delayable_is_pending(&bt_dev.rpa_update);
	zassert_ok(bt_le_adv_stop(), "Failed to stop advertising");

	zassert_false(timer_pending, "The RPA timer started for an advertiser using its identity");
}

#if defined(CONFIG_BT_OBSERVER)
static ZTEST(bt_id_public_api, test_scan_after_other_identity_adv_gets_new_rpa)
{
	bt_addr_le_t addr = test_addr(0x4aU);
	uint8_t irk[BT_IRK_SIZE] = {3U};
	struct bt_le_adv_param param = {
		.options = BT_LE_ADV_OPT_NONE,
		.interval_min = BT_GAP_ADV_FAST_INT_MIN_2,
		.interval_max = BT_GAP_ADV_FAST_INT_MAX_2,
	};
	bt_addr_t adv_rpa;
	bt_addr_t scan_rpa;
	int beside_err;
	int id;

	id = bt_id_create(&addr, irk);
	zassert_true(id > 0, "Failed to create a secondary identity: %d", id);
	param.id = (uint8_t)id;

	zassert_ok(bt_le_adv_start(&param, NULL, 0U, NULL, 0U), "Failed to start advertising");
	bt_addr_copy(&adv_rpa, &random_addr);

	/* The random address cannot change while advertising */
	beside_err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (beside_err == 0) {
		zassert_ok(bt_le_scan_stop(), "Failed to stop scanning");
	}

	zassert_ok(bt_le_adv_stop(), "Failed to stop advertising");

	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL), "Failed to start scanning");
	bt_addr_copy(&scan_rpa, &random_addr);
	zassert_ok(bt_le_scan_stop(), "Failed to stop scanning");

	zassert_true(bt_addr_matches_irk(&adv_rpa, irk),
		     "The advertiser did not use an RPA of its identity");
	zassert_ok(beside_err, "Passive scanning next to the advertiser failed: %d", beside_err);
	zassert_false(bt_addr_matches_irk(&scan_rpa, irk),
		      "The scanner used the RPA of the advertiser's identity");
	zassert_true(bt_addr_matches_irk(&scan_rpa, bt_dev.irk[BT_ID_DEFAULT]),
		     "The scanner did not use an RPA of the default identity");
}
#endif /* defined(CONFIG_BT_OBSERVER) */
#endif /* CONFIG_BT_BROADCASTER && (!CONFIG_BT_EXT_ADV || CONFIG_BT_EXT_ADV_LEGACY_SUPPORT) */

#if defined(CONFIG_BT_OBSERVER) && !defined(CONFIG_BT_BROADCASTER) &&                              \
	!defined(CONFIG_BT_CENTRAL) && defined(CONFIG_BT_RPA_TIMEOUT_DYNAMIC)
/* Scan through one expiry of the RPA timeout. Report whether
 * rpa_timeout() started the RPA timer again.
 */
static int scan_through_rpa_timeout(const struct bt_le_scan_param *param, uint16_t rpa_timeout_s,
				    bool *pending)
{
	int err;

	err = bt_le_scan_start(param, NULL);
	if (err != 0) {
		return err;
	}

	/* Wait half a second past the RPA timeout: rpa_timeout() has run,
	 * and the next expiry is still ahead.
	 */
	(void)k_sleep(K_MSEC(rpa_timeout_s * MSEC_PER_SEC + 500U));
	*pending = k_work_delayable_is_pending(&bt_dev.rpa_update);

	return bt_le_scan_stop();
}

static ZTEST(bt_id_public_api, test_rpa_timer_stops_without_active_scanner)
{
	const uint16_t rpa_timeout_s = 1U;
	struct bt_le_oob oob;
	bool passive_pending = false;
	bool active_pending = false;
	int passive_err;
	int active_err;

	zassert_ok(bt_le_set_rpa_timeout(rpa_timeout_s), "Failed to set the RPA timeout");
	/* Start a new RPA period, which uses the new timeout */
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &oob), "Failed to get the local address");

	passive_err = scan_through_rpa_timeout(BT_LE_SCAN_PASSIVE, rpa_timeout_s, &passive_pending);
	active_err = scan_through_rpa_timeout(BT_LE_SCAN_ACTIVE, rpa_timeout_s, &active_pending);

	zassert_ok(bt_le_set_rpa_timeout(CONFIG_BT_RPA_TIMEOUT),
		   "Failed to restore the RPA timeout");

	zassert_ok(passive_err, "Passive scanning failed: %d", passive_err);
	zassert_ok(active_err, "Active scanning failed: %d", active_err);
	zassert_false(passive_pending, "The RPA timer kept running for a passive scanner");
	zassert_true(active_pending, "The RPA timer stopped for an active scanner");
}
#endif /* Observer-only build with CONFIG_BT_RPA_TIMEOUT_DYNAMIC */

#if defined(CONFIG_BT_OBSERVER) && defined(CONFIG_BT_RPA_TIMEOUT_DYNAMIC)
static ZTEST(bt_id_public_api, test_scan_started_across_rpa_timeout_rotates)
{
	const uint16_t rpa_timeout_s = 1U;
	struct k_work_sync sync;
	struct bt_le_oob oob;
	bool expired_in_start;
	bt_addr_t scan_addr;
	bool timer_pending;
	bt_addr_t rotated;
	bool rsp_held;
	int err;

	zassert_ok(bt_le_set_rpa_timeout(rpa_timeout_s), "Failed to set the RPA timeout");
	/* Start a new RPA period, which uses the new timeout */
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &oob), "Failed to get the local address");
	bt_addr_copy(&scan_addr, &random_addr);

	/* The RPA timeout expires while the scan start waits for the Controller */
	hold_scan_param_rsp = true;
	err = bt_le_scan_start(BT_LE_SCAN_ACTIVE, NULL);
	rsp_held = !hold_scan_param_rsp;
	hold_scan_param_rsp = false;
	expired_in_start = !atomic_test_bit(bt_dev.flags, BT_DEV_RPA_VALID);

	/* Run the next rpa_timeout() now, which sees the scanner */
	timer_pending = k_work_flush_delayable(&bt_dev.rpa_update, &sync);
	bt_addr_copy(&rotated, &random_addr);

	if (err == 0) {
		zassert_ok(bt_le_scan_stop(), "Failed to stop scanning");
	}

	zassert_ok(bt_le_set_rpa_timeout(CONFIG_BT_RPA_TIMEOUT),
		   "Failed to restore the RPA timeout");

	zassert_ok(err, "Active scanning failed: %d", err);
	zassert_true(rsp_held, "The LE Set Scan Parameters response was not held back");
	zassert_true(expired_in_start, "The RPA timeout did not expire during the scan start");
	zassert_true(timer_pending, "The RPA timer stopped while the scanner was starting");
	zassert_false(bt_addr_eq(&rotated, &scan_addr), "The scanner kept the RPA it started with");
}
#endif /* defined(CONFIG_BT_OBSERVER) && defined(CONFIG_BT_RPA_TIMEOUT_DYNAMIC) */

#if defined(CONFIG_BT_CENTRAL)
/* The initiator shares the scanner's random address and cannot set a new one
 * while scanning, so the RPA stays valid under a passive scanner too.
 */
static ZTEST(bt_id_public_api, test_rpa_rotates_under_passive_scanner)
{
	struct k_work_sync sync;
	struct bt_le_oob oob;
	bt_addr_t scan_addr;
	bool timer_pending;
	bt_addr_t rotated;
	bool rpa_valid;
	bool scanning;

	/* Start a new RPA period, which starts the RPA timer */
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &oob), "Failed to get the local address");

	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL), "Failed to start scanning");
	bt_addr_copy(&scan_addr, &random_addr);

	/* Run rpa_timeout() now and wait for it */
	timer_pending = k_work_flush_delayable(&bt_dev.rpa_update, &sync);
	rpa_valid = atomic_test_bit(bt_dev.flags, BT_DEV_RPA_VALID);
	bt_addr_copy(&rotated, &random_addr);
	scanning = scan_enabled;

	zassert_ok(bt_le_scan_stop(), "Failed to stop scanning");

	zassert_true(timer_pending, "The RPA timer was not running");
	zassert_true(rpa_valid, "The RPA expired under the passive scanner");
	zassert_false(bt_addr_eq(&rotated, &scan_addr), "The RPA was not rotated");
	zassert_true(scanning, "The scanner was not enabled again after the rotation");
}

static ZTEST(bt_id_public_api, test_failed_rpa_rotation_keeps_scanning)
{
	struct k_work_sync sync;
	struct bt_le_oob oob;
	bool timer_pending;
	bool rpa_valid;
	bool scanning;

	/* Start a new RPA period, which starts the RPA timer */
	zassert_ok(bt_le_oob_get_local(BT_ID_DEFAULT, &oob), "Failed to get the local address");
	zassert_ok(bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL), "Failed to start scanning");

	/* Run rpa_timeout() now and make the creation of the new RPA fail */
	rand_failed = false;
	rand_failure = true;
	timer_pending = k_work_flush_delayable(&bt_dev.rpa_update, &sync);
	rand_failure = false;
	rpa_valid = atomic_test_bit(bt_dev.flags, BT_DEV_RPA_VALID);
	scanning = scan_enabled;

	zassert_ok(bt_le_scan_stop(), "Failed to stop scanning");

	zassert_true(timer_pending, "The RPA timer was not running");
	zassert_true(rand_failed, "The rotation did not try to create a new RPA");
	zassert_true(scanning, "The scanner was not enabled again after a failed rotation");
	zassert_true(rpa_valid, "The RPA in use was left invalid after a failed rotation");
}
#endif /* defined(CONFIG_BT_CENTRAL) */
#endif /* defined(CONFIG_BT_PRIVACY) */

/* The public identity address reaches the driver through the common driver
 * data, so that a driver can apply it while opening the transport rather than
 * from the setup() op. The Host sets it before every open, which includes
 * clearing it when the application has not created a public identity.
 */
ZTEST_SUITE(bt_hci_public_addr, NULL, NULL, NULL, NULL, NULL);

static ZTEST(bt_hci_public_addr, test_public_addr_reaches_the_driver)
{
	bt_addr_le_t public_addr = {
		.type = BT_ADDR_LE_PUBLIC,
		.a.val = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U},
	};
	int err;

	if (!IS_ENABLED(CONFIG_BT_HCI_SET_PUBLIC_ADDR)) {
		ztest_test_skip();
	}

	/* A public identity can only be the first one, so start from a closed
	 * transport whether or not another suite has opened it.
	 */
	err = bt_disable();
	zassert_true(err == 0 || err == -EALREADY, "Bluetooth disable gave %d", err);

	zassert_equal(bt_id_create(&public_addr, NULL), BT_ID_DEFAULT,
		      "Public identity address was not accepted");

	zassert_ok(bt_enable(NULL), "Bluetooth init with a public identity failed");
	zassert_true(opened_with_public_addr, "The driver was opened without a public address");
	zassert_mem_equal(&opened_with_addr, &public_addr.a, sizeof(opened_with_addr),
			  "The driver was opened with the wrong public address");

	/* bt_disable() drops the identities, so the next open must not be given
	 * the address this one left behind.
	 */
	zassert_ok(bt_disable(), "Bluetooth disable failed");
	zassert_ok(bt_enable(NULL), "Bluetooth re-init failed");
	zassert_false(opened_with_public_addr, "The driver was opened with a stale public address");
	/* The documented value for "no address", which is not BT_ADDR_NONE */
	zassert_true(bt_addr_eq(&opened_with_addr, BT_ADDR_ANY),
		     "No public address did not read as BT_ADDR_ANY");

	zassert_ok(bt_disable(), "Bluetooth disable failed");
}
#endif /* CONFIG_BT_SETTINGS */
