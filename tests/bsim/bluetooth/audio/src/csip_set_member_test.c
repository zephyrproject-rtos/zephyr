/*
 * Copyright (c) 2019 Bose Corporation
 * Copyright (c) 2020-2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/audio/csip.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include "bs_tracing.h"
#include "bstests.h"
#include "common.h"

LOG_MODULE_REGISTER(csip_set_member_test);

#ifdef CONFIG_BT_CSIP_SET_MEMBER
static struct bt_csip_set_member_svc_inst *svc_inst;
extern enum bst_result_t bst_result;
static volatile bool g_locked;
static uint8_t sirk_read_req_rsp = BT_CSIP_READ_SIRK_REQ_RSP_ACCEPT;
struct bt_csip_set_member_register_param param = {
	.lockable = true,
	/* Using the CSIS test sample SIRK */
	.sirk = TEST_SAMPLE_SIRK,
};

static void csip_lock_changed_cb(struct bt_conn *conn,
				 struct bt_csip_set_member_svc_inst *svc_inst,
				 bool locked)
{
	ARG_UNUSED(svc_inst);

	LOG_INF("Client %p %s the lock", conn, locked ? "locked" : "released");
	g_locked = locked;
}

static uint8_t sirk_read_req_cb(struct bt_conn *conn,
				struct bt_csip_set_member_svc_inst *svc_inst)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(svc_inst);

	return sirk_read_req_rsp;
}

static struct bt_csip_set_member_cb csip_cbs = {
	.lock_changed = csip_lock_changed_cb,
	.sirk_read_req = sirk_read_req_cb,
};

static void bt_ready(int err)
{
	struct bt_le_ext_adv *ext_adv;

	if (err != 0) {
		FAIL("Bluetooth init failed (err %d)\n", err);
		return;
	}

	LOG_INF("Audio Server: Bluetooth initialized");

	param.cb = &csip_cbs;

	err = bt_csip_set_member_register(&param, &svc_inst);
	if (err != 0) {
		FAIL("Could not register CSIP (err %d)\n", err);
		return;
	}

	err = bt_csip_set_member_generate_rsi(svc_inst, csip_rsi);
	if (err != 0) {
		FAIL("Failed to generate RSI (err %d)\n", err);
		return;
	}

	setup_connectable_adv(&ext_adv);
}

static void test_sirk(void)
{
	const uint8_t new_sirk[] = {0xFFU, 0xCCU, 0x72U, 0xDDU, 0x86U, 0x8CU, 0xCDU, 0xCEU,
				    0x22U, 0xFDU, 0xA1U, 0x21U, 0x09U, 0x7DU, 0x7DU, 0x45U};
	struct bt_csip_set_member_set_info info;
	int err;

	LOG_INF("Setting new SIRK");
	err = bt_csip_set_member_sirk(svc_inst, new_sirk);
	if (err != 0) {
		FAIL("Failed to set SIRK: %d\n", err);
		return;
	}

	LOG_INF("Getting new SIRK");
	err = bt_csip_set_member_get_info(svc_inst, &info);
	if (err != 0) {
		FAIL("Failed to get SIRK: %d\n", err);
		return;
	}

	if (memcmp(new_sirk, info.sirk, BT_CSIP_SIRK_SIZE) != 0) {
		FAIL("The SIRK set and the set SIRK were different\n");
		return;
	}

	LOG_INF("New SIRK correctly set and retrieved");
}

static void update_set_size_and_rank(void)
{
	struct bt_csip_set_member_set_info info;
	uint8_t old_set_size;
	uint8_t old_rank;
	uint8_t new_set_size;
	uint8_t new_rank;
	int err;

	err = bt_csip_set_member_get_info(svc_inst, &info);
	if (err != 0) {
		FAIL("Failed to get SIRK: %d\n", err);
		return;
	}

	/* Simulate a new device being added as rank 1 to the set, making the set size increase by 1
	 * and this device's rank increase by 1
	 */
	old_set_size = info.set_size;
	old_rank = info.rank;
	new_set_size = old_set_size + 1U;
	new_rank = old_rank + 1U;

	LOG_INF("Setting new SIRK");
	err = bt_csip_set_member_set_size_and_rank(svc_inst, new_set_size, new_rank);
	if (err != 0) {
		FAIL("Failed to set new size and rank: %d\n", err);
		return;
	}

	LOG_INF("Getting new SIRK");
	err = bt_csip_set_member_get_info(svc_inst, &info);
	if (err != 0) {
		FAIL("Failed to get SIRK: %d\n", err);
		return;
	}

	if (info.set_size != new_set_size) {
		FAIL("Unexpected set size %u != %u\n", info.set_size, new_set_size);
		return;
	}

	if (info.rank != new_rank) {
		FAIL("Unexpected rank %u != %u\n", info.rank, new_rank);
		return;
	}

	LOG_INF("New size correctly set and retrieved");
}

static void test_main(void)
{
	int err;

	err = bt_enable(bt_ready);

	if (err != 0) {
		FAIL("Bluetooth init failed (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);

	if (param.lockable) {
		/* Waiting for lock */
		WAIT_FOR_COND(g_locked);
		/* Waiting for lock release */
		WAIT_FOR_COND(!g_locked);
		/* Waiting for lock */
		WAIT_FOR_COND(g_locked);
		/* Waiting for lock release */
		WAIT_FOR_COND(!g_locked);
	}

	WAIT_FOR_UNSET_FLAG(flag_connected);

	err = bt_csip_set_member_unregister(svc_inst);
	if (err != 0) {
		FAIL("Could not unregister CSIP (err %d)\n", err);
		return;
	}
	svc_inst = NULL;

	PASS("CSIP Set member passed: Client successfully disconnected\n");
}

static void test_force_release(void)
{
	int err;

	err = bt_enable(bt_ready);

	if (err != 0) {
		FAIL("Bluetooth init failed (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);

	WAIT_FOR_COND(g_locked);
	LOG_INF("Force releasing set");
	err = bt_csip_set_member_lock(svc_inst, false, true);
	if (err != 0) {
		FAIL("Could not force release set (err %d)\n", err);
		return;
	}

	WAIT_FOR_UNSET_FLAG(flag_connected);

	err = bt_csip_set_member_unregister(svc_inst);
	if (err != 0) {
		FAIL("Could not unregister CSIP (err %d)\n", err);
		return;
	}
	svc_inst = NULL;

	PASS("CSIP Set member passed: Client successfully disconnected\n");
}

static void test_csip_enc(void)
{
	LOG_INF("Running %s", __func__);
	sirk_read_req_rsp = BT_CSIP_READ_SIRK_REQ_RSP_ACCEPT_ENC;
	test_main();
}

static void test_new_sirk(void)
{
	int err;

	err = bt_enable(bt_ready);

	if (err != 0) {
		FAIL("Bluetooth init failed (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);

	backchannel_sync_send_all();
	backchannel_sync_wait_all();

	test_sirk();

	WAIT_FOR_UNSET_FLAG(flag_connected);

	err = bt_csip_set_member_unregister(svc_inst);
	if (err != 0) {
		FAIL("Could not unregister CSIP (err %d)\n", err);
		return;
	}
	svc_inst = NULL;

	PASS("CSIP Set member passed: Client successfully disconnected\n");
}

static void test_new_set_size_and_rank(void)
{
	int err;

	err = bt_enable(bt_ready);

	if (err != 0) {
		FAIL("Bluetooth init failed (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);

	backchannel_sync_send_all();
	backchannel_sync_wait_all();

	update_set_size_and_rank();

	WAIT_FOR_UNSET_FLAG(flag_connected);

	err = bt_csip_set_member_unregister(svc_inst);
	if (err != 0) {
		FAIL("Could not unregister CSIP (err %d)\n", err);
		return;
	}
	svc_inst = NULL;

	PASS("CSIP Set member passed: Client successfully disconnected\n");
}

static void test_register(void)
{
	for (size_t iteration = 0U; iteration < 5U; iteration++) {
		struct bt_csip_set_member_svc_inst
			*svc_insts[CONFIG_BT_CSIP_SET_MEMBER_MAX_INSTANCE_COUNT];
		int err;

		LOG_INF("Running iteration %zu", iteration + 1);

		/* Run with different parameters for each iteration */
		param.lockable = !param.lockable;
		param.rank = iteration % 2;
		param.set_size = iteration % 3;

		ARRAY_FOR_EACH(svc_insts, i) {
			err = bt_csip_set_member_register(&param, &svc_insts[i]);
			if (err != 0) {
				FAIL("[%zu]: Could not register CSIS (err %d)\n", i, err);
				return;
			}
		}

		err = bt_csip_set_member_register(&param, &svc_inst);
		if (err == 0) {
			FAIL("Registered more CSIS than expected\n");
			return;
		}

		ARRAY_FOR_EACH(svc_insts, i) {
			err = bt_csip_set_member_unregister(svc_insts[i]);
			if (err != 0) {
				FAIL("[%zu]: Could not unregister CSIS (err %d)\n", i, err);
				return;
			}
			svc_insts[i] = NULL;
		}
	}

	PASS("CSIP Set member register passed\n");
	/* We can terminate the test immediately here as there is no peer devices we keep
	 * communicating with.
	 */
	bs_trace_silent_exit(0);
}

static void test_args(int argc, char *argv[])
{
	for (size_t argn = 0U; argn < argc; argn++) {
		const char *arg = argv[argn];

		if (strcmp(arg, "size") == 0) {
			argn++;
			param.set_size = strtol(argv[argn], NULL, 10);
		} else if (strcmp(arg, "rank") == 0) {
			argn++;
			param.rank = strtol(argv[argn], NULL, 10);
		} else if (strcmp(arg, "not-lockable") == 0) {
			param.lockable = false;
		} else if (strcmp(arg, "sirk") == 0) {
			size_t len;

			argn++;

			len = hex2bin(argv[argn], strlen(argv[argn]), param.sirk,
				      sizeof(param.sirk));
			if (len == 0U) {
				FAIL("Could not parse SIRK");
				return;
			}
		} else {
			FAIL("Invalid arg: %s", arg);
		}
	}
}

/* A CSIS that declares each characteristic twice, with different values. The ones that can be
 * notified are declared first with Notify and then without. The client shall use the first
 * declaration of each.
 */
#define REDECLARED_NOTIFY_CNT 3 /* Characteristics that the client subscribes to */

struct redeclared_sirk {
	uint8_t type;
	uint8_t value[BT_CSIP_SIRK_SIZE];
} __packed;

static const struct redeclared_sirk redeclared_sirk_first = {
	.type = 0x01U, /* Plain */
	.value = TEST_SAMPLE_SIRK,
};
static const struct redeclared_sirk redeclared_sirk_second = {
	.type = 0x01U, /* Plain */
};
static const uint8_t redeclared_size_first = REDECLARED_CSIS_SET_SIZE;
static const uint8_t redeclared_size_second = REDECLARED_CSIS_SET_SIZE + 1U;
static const uint8_t redeclared_rank_first = REDECLARED_CSIS_RANK;
static const uint8_t redeclared_rank_second = REDECLARED_CSIS_RANK + 1U;
static const uint8_t redeclared_lock_first = 0x01U;  /* Unlocked */
static const uint8_t redeclared_lock_second = 0x02U; /* Locked */
static atomic_t redeclared_subscribed_cnt;

static ssize_t redeclared_read_u8(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				  void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data, sizeof(uint8_t));
}

static ssize_t redeclared_read_sirk(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				    void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data,
				 sizeof(struct redeclared_sirk));
}

static void redeclared_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);

	if (value == BT_GATT_CCC_NOTIFY) {
		(void)atomic_inc(&redeclared_subscribed_cnt);
	}
}

#define REDECLARED_CHRC(_uuid, _props, _read, _value)                                              \
	BT_GATT_CHARACTERISTIC(_uuid, _props, BT_GATT_PERM_READ, _read, NULL, (void *)(_value))

/* Declare a characteristic first with Notify and then without */
#define REDECLARED_NOTIFY_CHRC(_uuid, _props, _read, _first, _second)                              \
	REDECLARED_CHRC(_uuid, (_props) | BT_GATT_CHRC_NOTIFY, _read, _first),                     \
		BT_GATT_CCC(redeclared_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),       \
		REDECLARED_CHRC(_uuid, _props, _read, _second)

static struct bt_gatt_attr redeclared_csis_attrs[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_CSIS),
	REDECLARED_NOTIFY_CHRC(BT_UUID_CSIS_SIRK, BT_GATT_CHRC_READ, redeclared_read_sirk,
			       &redeclared_sirk_first, &redeclared_sirk_second),
	REDECLARED_NOTIFY_CHRC(BT_UUID_CSIS_SET_SIZE, BT_GATT_CHRC_READ, redeclared_read_u8,
			       &redeclared_size_first, &redeclared_size_second),
	/* The coordinator test does not write the lock */
	REDECLARED_NOTIFY_CHRC(BT_UUID_CSIS_SET_LOCK, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
			       redeclared_read_u8, &redeclared_lock_first,
			       &redeclared_lock_second),
	REDECLARED_CHRC(BT_UUID_CSIS_RANK, BT_GATT_CHRC_READ, redeclared_read_u8,
			&redeclared_rank_first),
	REDECLARED_CHRC(BT_UUID_CSIS_RANK, BT_GATT_CHRC_READ, redeclared_read_u8,
			&redeclared_rank_second),
};

static struct bt_gatt_service redeclared_csis_svc = BT_GATT_SERVICE(redeclared_csis_attrs);

static void test_redeclared_chrc(void)
{
	struct bt_le_ext_adv *ext_adv;
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	err = bt_gatt_service_register(&redeclared_csis_svc);
	if (err != 0) {
		FAIL("Failed to register CSIS (err %d)\n", err);
		return;
	}

	setup_connectable_adv(&ext_adv);

	WAIT_FOR_FLAG(flag_connected);

	/* The client subscribes through the first declaration of each */
	WAIT_FOR_COND(atomic_get(&redeclared_subscribed_cnt) == REDECLARED_NOTIFY_CNT);

	PASS("CSIP set member with repeated characteristic declarations passed\n");
}

static const struct bst_test_instance test_connect[] = {
	{
		.test_id = "csip_set_member",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_member_release",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_force_release,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_member_enc",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_csip_enc,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_member_new_sirk",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_new_sirk,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_member_new_size_and_rank",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_new_set_size_and_rank,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_member_register",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_register,
		.test_args_f = test_args,
	},
	{
		.test_id = "csip_set_member_redeclared_chrc",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_redeclared_chrc,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_csip_set_member_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_connect);
}
#else

struct bst_test_list *test_csip_set_member_install(struct bst_test_list *tests)
{
	return tests;
}

#endif /* CONFIG_BT_CSIP_SET_MEMBER */
