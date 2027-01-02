/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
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
#include <psa/crypto.h>

#include "common/long_wq.h"
#include "host/ecc.h"
#include "host/hci_core.h"
#include "host/smp.h"

#define DT_DRV_COMPAT zephyr_bt_hci_test

/* Parameters zeroed for commands without a dedicated handler, large enough for the return
 * parameters of any command the Host sends during bring-up.
 */
#define GENERIC_RP_SIZE 64U

/* The ECC operations take no simulated time, so this only bounds a failed wait. */
#define ECC_TIMEOUT K_SECONDS(1)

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

static void generic_success(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_evt_cc_status *rp;

	rp = cmd_complete(evt, GENERIC_RP_SIZE, opcode);
	(void)memset(rp, 0, GENERIC_RP_SIZE);
	rp->status = BT_HCI_ERR_SUCCESS;
}

static void read_local_features(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_local_features *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->features, 0, sizeof(rp->features));
	/* LE supported, BR/EDR not supported */
	rp->features[4] = BIT(5) | BIT(6);
}

static void read_supported_commands(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_supported_commands *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->commands, 0xFF, sizeof(rp->commands));
}

static void read_bd_addr(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_read_bd_addr *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->bdaddr = (bt_addr_t){ .val = { 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6 } };
}

static void le_read_buffer_size(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->le_max_len = sys_cpu_to_le16(27U);
	rp->le_max_num = CONFIG_BT_BUF_ACL_TX_COUNT;
}

static void le_read_supp_states(struct net_buf **evt, uint16_t opcode)
{
	struct bt_hci_rp_le_read_supp_states *rp;

	rp = cmd_complete(evt, sizeof(*rp), opcode);
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->le_states, 0xFF, sizeof(rp->le_states));
}

static void cmd_handle(const struct device *dev, struct net_buf *cmd)
{
	struct net_buf *evt = NULL;
	struct bt_hci_cmd_hdr *hdr;
	uint16_t opcode;

	hdr = net_buf_pull_mem(cmd, sizeof(*hdr));
	opcode = sys_le16_to_cpu(hdr->opcode);

	switch (opcode) {
	case BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS:
		/* Has no response */
		return;
	case BT_HCI_OP_READ_LOCAL_FEATURES:
		read_local_features(&evt, opcode);
		break;
	case BT_HCI_OP_READ_SUPPORTED_COMMANDS:
		read_supported_commands(&evt, opcode);
		break;
	case BT_HCI_OP_READ_BD_ADDR:
		read_bd_addr(&evt, opcode);
		break;
	case BT_HCI_OP_LE_READ_BUFFER_SIZE:
		le_read_buffer_size(&evt, opcode);
		break;
	case BT_HCI_OP_LE_READ_SUPP_STATES:
		le_read_supp_states(&evt, opcode);
		break;
	default:
		generic_success(&evt, opcode);
		break;
	}

	bt_hci_recv(dev, evt);
}

/* The SMP PDUs the host sent, by code, the last public key among them, and
 * the ACL packets it has not been told about yet
 */
static struct {
	struct k_sem sent;
	atomic_t codes;
	atomic_t fail_cnt;
	uint8_t pkey[BT_PUB_KEY_LEN];
	uint8_t pdu[80];
	size_t len;
	atomic_t unreported;
	uint16_t handle;
} smp_tx;

static void completed_handler(struct k_work *work)
{
	struct bt_hci_evt_num_completed_packets *ev;
	struct bt_hci_handle_count *hc;
	struct net_buf *evt;
	atomic_val_t count;

	ARG_UNUSED(work);

	count = atomic_clear(&smp_tx.unreported);
	if (count == 0) {
		return;
	}

	evt = bt_buf_get_evt(BT_HCI_EVT_NUM_COMPLETED_PACKETS, false, K_FOREVER);
	evt_create(evt, BT_HCI_EVT_NUM_COMPLETED_PACKETS, sizeof(*ev) + sizeof(*hc));
	ev = net_buf_add(evt, sizeof(*ev));
	ev->num_handles = 1U;
	hc = net_buf_add(evt, sizeof(*hc));
	hc->handle = sys_cpu_to_le16(smp_tx.handle);
	hc->count = sys_cpu_to_le16((uint16_t)count);

	bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), evt);
}

static K_WORK_DEFINE(completed_work, completed_handler);

static void acl_handle(struct net_buf *acl)
{
	struct bt_hci_acl_hdr *hdr;
	uint16_t handle;

	hdr = net_buf_pull_mem(acl, sizeof(*hdr));
	handle = sys_le16_to_cpu(hdr->handle);

	/* Reassemble the L2CAP PDU, which the 27-octet buffers fragment */
	if (bt_acl_flags_pb(bt_acl_flags(handle)) == BT_ACL_START_NO_FLUSH) {
		smp_tx.len = 0U;
	}

	if (smp_tx.len + acl->len <= sizeof(smp_tx.pdu)) {
		(void)memcpy(&smp_tx.pdu[smp_tx.len], acl->data, acl->len);
		smp_tx.len += acl->len;
	}

	if (smp_tx.len > 4U && smp_tx.len == 4U + sys_get_le16(&smp_tx.pdu[0]) &&
	    sys_get_le16(&smp_tx.pdu[2]) == BT_L2CAP_CID_SMP) {
		uint8_t code = smp_tx.pdu[4];

		if (code == BT_SMP_CMD_PUBLIC_KEY && smp_tx.len == 5U + BT_PUB_KEY_LEN) {
			(void)memcpy(smp_tx.pkey, &smp_tx.pdu[5], BT_PUB_KEY_LEN);
		}

		if (code == BT_SMP_CMD_PAIRING_FAIL) {
			(void)atomic_inc(&smp_tx.fail_cnt);
		}

		atomic_set_bit(&smp_tx.codes, code);
		k_sem_give(&smp_tx.sent);
	}

	smp_tx.handle = bt_acl_handle(handle);
	(void)atomic_inc(&smp_tx.unreported);
	(void)k_work_submit(&completed_work);
}

static int driver_open(const struct device *dev)
{
	ARG_UNUSED(dev);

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

	if (type == BT_HCI_H4_CMD) {
		cmd_handle(dev, buf);
	} else if (type == BT_HCI_H4_ACL) {
		acl_handle(buf);
	}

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

/* The key generations of ecc.c, held in progress or failed on request */
static struct {
	struct k_sem entered;
	struct k_sem release;
	atomic_t hold;
	atomic_t fail;
} keygen;

/* ecc.c is built with its psa_generate_key() calls renamed to this function (see CMakeLists.txt),
 * so that its key generations can be held or failed here without a test hook in ecc.c.
 */
psa_status_t test_psa_generate_key(const psa_key_attributes_t *attributes,
				   mbedtls_svc_key_id_t *key);

psa_status_t test_psa_generate_key(const psa_key_attributes_t *attributes,
				   mbedtls_svc_key_id_t *key)
{
	if (atomic_get(&keygen.fail) != 0) {
		return PSA_ERROR_INSUFFICIENT_MEMORY;
	}

	if (atomic_get(&keygen.hold) != 0) {
		__maybe_unused int err;

		k_sem_give(&keygen.entered);
		err = k_sem_take(&keygen.release, K_FOREVER);
		__ASSERT_NO_MSG(err == 0);
	}

	return psa_generate_key(attributes, key);
}

static void keygen_release(void)
{
	(void)atomic_clear(&keygen.hold);
	k_sem_give(&keygen.release);
}

/* What the ECC callback under test was given, and where it ran */
static struct {
	struct k_sem called;
	unsigned int calls;
	bool key;
	bool on_bt_workq;
	uint8_t pub_key[BT_PUB_KEY_LEN];
} seen;

static void record_call(const uint8_t *key)
{
	seen.calls++;
	seen.key = (key != NULL);
	seen.on_bt_workq = bt_is_work_thread();
	k_sem_give(&seen.called);
}

static void record_pub_key(const uint8_t key[BT_PUB_KEY_LEN])
{
	if (key != NULL) {
		(void)memcpy(seen.pub_key, key, BT_PUB_KEY_LEN);
	}

	record_call(key);
}

static void noop_handler(struct k_work *work)
{
	ARG_UNUSED(work);
}

/* Return once the work items queued so far on the Bluetooth workqueue have run */
static void drain_bt_workq(void)
{
	struct k_work_sync sync;
	struct k_work work;

	k_work_init(&work, noop_handler);
	zassert_equal(bt_work_submit(&work), 1, "Work item not queued");
	(void)k_work_flush(&work, &sync);
}

/* The test thread is cooperative, so the other threads only run while it blocks. They take no
 * simulated time on native_sim, so any sleep lets them run until they wait.
 */
static void run_other_threads(void)
{
	(void)k_sleep(K_MSEC(10));
}

/* The workqueue that ecc.c computes on */
static int ecc_workq_submit(struct k_work *work)
{
	if (IS_ENABLED(CONFIG_BT_LONG_WQ)) {
		return bt_long_wq_submit(work);
	}

	return k_work_submit(work);
}

/* Return once the ECC operations queued so far have completed and their results have been
 * delivered
 */
static void settle(void)
{
	struct k_work_sync sync;
	struct k_work work;

	k_work_init(&work, noop_handler);
	zassert_equal(ecc_workq_submit(&work), 1, "Work item not queued");
	(void)k_work_flush(&work, &sync);

	drain_bt_workq();
}

/* Request the local public key, unless there is one or this has requested it already */
static int pub_key_request(void)
{
	static struct bt_pub_key_cb cb;
	int err;

	err = bt_pub_key_gen(&cb);

	return (err == -EALREADY) ? 0 : err;
}

/* Return the local public key requested by the test once it is published, or NULL if it is not
 * within ECC_TIMEOUT.
 */
static const uint8_t *wait_for_pub_key(void)
{
	k_timepoint_t end = sys_timepoint_calc(ECC_TIMEOUT);

	while (bt_pub_key_get() == NULL && !sys_timepoint_expired(end)) {
		run_other_threads();
	}

	return bt_pub_key_get();
}

#define OOB_THREADS    2U
#define OOB_STACK_SIZE 4096U

static K_THREAD_STACK_ARRAY_DEFINE(oob_stacks, OOB_THREADS, OOB_STACK_SIZE);
static struct k_thread oob_threads[OOB_THREADS];

/* The threads that oob_start() has started since the last after() */
static k_tid_t oob_tids[OOB_THREADS];

static struct {
	struct bt_le_oob oob;
	int err;
} oob_results[OOB_THREADS];

static void oob_thread(void *p1, void *p2, void *p3)
{
	size_t i = POINTER_TO_UINT(p1);

	ARGS_UNUSED(p2, p3);

	oob_results[i].err = bt_le_oob_get_local(BT_ID_DEFAULT, &oob_results[i].oob);
}

/* -EBUSY if the thread of index i has been started by this test already */
static int oob_start(size_t i)
{
	if (oob_tids[i] != NULL) {
		return -EBUSY;
	}

	oob_tids[i] = k_thread_create(&oob_threads[i], oob_stacks[i],
				      K_THREAD_STACK_SIZEOF(oob_stacks[i]), oob_thread,
				      UINT_TO_POINTER(i), NULL, NULL, K_PRIO_PREEMPT(1), 0,
				      K_NO_WAIT);

	return 0;
}

static void *setup(void)
{
	zassert_ok(bt_enable(NULL));

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_init(&keygen.entered, 0, 1);
	k_sem_init(&keygen.release, 0, 1);
	(void)atomic_clear(&keygen.hold);
	(void)atomic_clear(&keygen.fail);

	k_sem_init(&seen.called, 0, 1);
	seen.calls = 0U;
	seen.key = false;
	seen.on_bt_workq = false;

	zassert_ok(pub_key_request());
	zassert_not_null(wait_for_pub_key(), "Local public key not generated");
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* A failed test can leave an OOB thread waiting for a key */
	ARRAY_FOR_EACH(oob_tids, i) {
		if (oob_tids[i] != NULL) {
			k_thread_abort(oob_tids[i]);
			oob_tids[i] = NULL;
		}
	}
}

ZTEST_SUITE(host_ecc_context, NULL, setup, before, after, NULL);

/* SMP continues pairing from the ECC callbacks, so they have to run on the Bluetooth workqueue,
 * serialized with the PDUs and the disconnection of the same connection.
 */
static ZTEST(host_ecc_context, test_dh_key_delivered_on_bt_workq)
{
	zassert_ok(bt_dh_key_gen(bt_pub_key_get(), record_call));
	zassert_ok(k_sem_take(&seen.called, ECC_TIMEOUT), "DH key callback not called");

	zassert_true(seen.key, "No DH key");
	zassert_true(seen.on_bt_workq, "DH key not delivered on the Bluetooth workqueue");
}

static ZTEST(host_ecc_context, test_pub_key_delivered_on_bt_workq)
{
	static struct bt_pub_key_cb cb = { .func = record_call };
	int disable_err;
	int enable_err;
	int gen_err;

	disable_err = bt_disable();
	enable_err = bt_enable(NULL);
	gen_err = bt_pub_key_gen(&cb);

	zassert_ok(disable_err);
	zassert_ok(enable_err);
	zassert_ok(gen_err);
	zassert_ok(k_sem_take(&seen.called, ECC_TIMEOUT), "Public key callback not called");

	zassert_true(seen.key, "No public key");
	zassert_true(seen.on_bt_workq, "Public key not delivered on the Bluetooth workqueue");
}

/* A published key stays until it is dropped: pairings and OOB data may be using it. */
static ZTEST(host_ecc_context, test_pub_key_gen_keeps_key)
{
	static struct bt_pub_key_cb cb = { .func = record_call };
	uint8_t key[BT_PUB_KEY_LEN];
	int gen_err;

	(void)memcpy(key, bt_pub_key_get(), sizeof(key));

	gen_err = bt_pub_key_gen(&cb);
	settle();

	zassert_equal(gen_err, -EALREADY, "bt_pub_key_gen() returned %d", gen_err);
	zassert_equal(seen.calls, 0U, "Public key callback called %u times", seen.calls);
	zassert_mem_equal(bt_pub_key_get(), key, sizeof(key), "Published public key replaced");
}

struct workq_blocker {
	struct k_work work;
	struct k_sem release;
};

static void workq_blocker_handler(struct k_work *work)
{
	struct workq_blocker *blocker = CONTAINER_OF(work, struct workq_blocker, work);
	__maybe_unused int err;

	err = k_sem_take(&blocker->release, K_FOREVER);
	__ASSERT_NO_MSG(err == 0);
}

/* A public key still waiting for its delivery when bt_disable() comes is not published: the
 * disable completes the callback without a key, and the next enable generates a new one.
 */
static ZTEST(host_ecc_context, test_pub_key_delivery_after_disable)
{
	static struct bt_pub_key_cb cb = { .func = record_call };
	static struct workq_blocker blocker;
	unsigned int calls_while_held;
	int disable_err[2];
	int submit_ret;
	int enable_err;
	int gen_err;

	k_work_init(&blocker.work, workq_blocker_handler);
	k_sem_init(&blocker.release, 0, 1);

	/* The key is generated while the other threads run, and its delivery waits behind the
	 * blocker. Nothing is asserted before the releases, which a failed assertion would skip.
	 */
	disable_err[0] = bt_disable();
	(void)atomic_set(&keygen.hold, 1);
	enable_err = bt_enable(NULL);
	gen_err = bt_pub_key_gen(&cb);
	submit_ret = bt_work_submit(&blocker.work);
	keygen_release();
	run_other_threads();
	calls_while_held = seen.calls;
	disable_err[1] = bt_disable();

	k_sem_give(&blocker.release);
	drain_bt_workq();

	zassert_ok(disable_err[0]);
	zassert_ok(enable_err);
	zassert_ok(gen_err);
	zassert_equal(submit_ret, 1, "Work item not queued");
	zassert_equal(calls_while_held, 0U,
		      "Public key delivered while the Bluetooth workqueue was held");
	zassert_ok(disable_err[1]);
	zassert_equal(seen.calls, 1U, "Public key callback called %u times", seen.calls);
	zassert_false(seen.key, "Public key callback given a key after the disable");
	zassert_is_null(bt_pub_key_get(), "Public key published after the disable");

	zassert_ok(bt_enable(NULL));
	zassert_ok(pub_key_request());
	zassert_not_null(wait_for_pub_key(), "No public key after the enable");
}

/* A DH Key calculation still pending when bt_disable() comes does not keep a new public key from
 * being generated after the next bt_enable().
 */
static ZTEST(host_ecc_context, test_pub_key_after_disable_during_dh_key)
{
	static struct workq_blocker blocker;
	uint8_t old_key[BT_PUB_KEY_LEN];
	const uint8_t *key;
	int disable_err;
	int enable_err;
	int gen_err;
	int dh_err;

	(void)memcpy(old_key, bt_pub_key_get(), sizeof(old_key));

	k_work_init(&blocker.work, workq_blocker_handler);
	k_sem_init(&blocker.release, 0, 1);
	zassert_equal(ecc_workq_submit(&blocker.work), 1, "Work item not queued");

	/* The calculation waits behind the blocker across the disable and the enable. Nothing is
	 * asserted before the release, which a failed assertion would skip.
	 */
	dh_err = bt_dh_key_gen(old_key, record_call);
	disable_err = bt_disable();
	enable_err = bt_enable(NULL);
	gen_err = pub_key_request();

	k_sem_give(&blocker.release);
	settle();
	key = wait_for_pub_key();

	zassert_ok(dh_err);
	zassert_ok(disable_err);
	zassert_ok(enable_err);
	zassert_ok(gen_err);
	zassert_not_null(key, "No public key after the enable");
	zassert_false(util_memeq(key, old_key, sizeof(old_key)),
		      "Public key of the previous enable kept");
}

/* A generation queued before bt_disable() can still be running when a key is requested after the
 * next bt_enable(), which queues it once more. The key published for that request must stay.
 */
static ZTEST(host_ecc_context, test_pub_key_kept_after_queued_again)
{
	static struct bt_pub_key_cb cb = { .func = record_pub_key };
	static struct workq_blocker blocker;
	int disable_err[2];
	int enable_err[2];
	int gen_err[2];

	k_work_init(&blocker.work, workq_blocker_handler);
	k_sem_init(&blocker.release, 0, 1);
	zassert_equal(ecc_workq_submit(&blocker.work), 1, "Work item not queued");

	/* The generation waits behind the blocker, and the disable ends its request. Nothing is
	 * asserted before the releases, which a failed assertion would skip.
	 */
	disable_err[0] = bt_disable();
	enable_err[0] = bt_enable(NULL);
	gen_err[0] = pub_key_request();
	disable_err[1] = bt_disable();

	/* The generation requested first gets to run, and is held if it starts: it can still be
	 * running when the key is requested again.
	 */
	(void)atomic_set(&keygen.hold, 1);
	k_sem_give(&blocker.release);
	run_other_threads();
	enable_err[1] = bt_enable(NULL);
	gen_err[1] = bt_pub_key_gen(&cb);

	keygen_release();
	settle();

	zassert_ok(disable_err[0]);
	zassert_ok(enable_err[0]);
	zassert_ok(gen_err[0]);
	zassert_ok(disable_err[1]);
	zassert_ok(enable_err[1]);
	zassert_ok(gen_err[1]);
	zassert_equal(seen.calls, 1U, "Public key callback called %u times", seen.calls);
	zassert_true(seen.key, "No public key");
	zassert_not_null(bt_pub_key_get(), "No public key published");
	zassert_mem_equal(bt_pub_key_get(), seen.pub_key, BT_PUB_KEY_LEN,
			  "Published public key replaced");
}

/* A public key callback registered after SMP's, so called before it: the key is published, and
 * SMP has not been told yet.
 */
static struct {
	struct k_sem entered;
	struct k_sem release;
	uint8_t key[BT_PUB_KEY_LEN];
} delivery;

static void hold_delivery(const uint8_t key[BT_PUB_KEY_LEN])
{
	if (key != NULL) {
		(void)memcpy(delivery.key, key, BT_PUB_KEY_LEN);
	}

	__maybe_unused int err;

	k_sem_give(&delivery.entered);
	err = k_sem_take(&delivery.release, K_FOREVER);
	__ASSERT_NO_MSG(err == 0);
}

/* OOB data asked for after bt_disable() and bt_enable() waits for a new key instead of being made
 * with the previous one.
 */
static ZTEST(host_ecc_context, test_oob_data_waits_for_new_pub_key)
{
	struct bt_le_oob oob;
	int entered_err;
	int disable_err;
	int enable_err;
	int start_err;
	int join_err;
	int oob_err;

	/* Nothing is asserted before the release, which a failed assertion would skip. */
	disable_err = bt_disable();
	(void)atomic_set(&keygen.hold, 1);
	enable_err = bt_enable(NULL);
	start_err = oob_start(0);
	entered_err = k_sem_take(&keygen.entered, ECC_TIMEOUT);
	keygen_release();

	join_err = k_thread_join(&oob_threads[0], ECC_TIMEOUT);
	settle();

	zassert_ok(disable_err);
	zassert_ok(enable_err);
	zassert_ok(entered_err, "No key generation");
	zassert_ok(start_err, "OOB thread already started");
	zassert_ok(join_err);
	zassert_ok(oob_results[0].err, "OOB data: %d", oob_results[0].err);

	oob_err = bt_le_oob_get_local(BT_ID_DEFAULT, &oob);
	zassert_ok(oob_err);
	zassert_mem_equal(oob_results[0].oob.le_sc_data.c, oob.le_sc_data.c,
			  sizeof(oob.le_sc_data.c), "OOB data made with another public key");
}

struct oob_request {
	struct k_work work;
	struct k_sem done;
	int err;
};

static void oob_request_handler(struct k_work *work)
{
	struct oob_request *req = CONTAINER_OF(work, struct oob_request, work);
	struct bt_le_oob oob;

	req->err = bt_le_oob_get_local(BT_ID_DEFAULT, &oob);
	k_sem_give(&req->done);
}

/* OOB data asked for without a key on a workqueue that generates or delivers the key is refused at
 * once: a wait for the key there could only time out.
 */
static void oob_data_on_workq_without_key(int (*submit)(struct k_work *work))
{
	static struct oob_request req;
	int entered_err;
	int disable_err;
	int enable_err;
	int submit_ret;
	int done_err;

	k_work_init(&req.work, oob_request_handler);
	k_sem_init(&req.done, 0, 1);

	/* Nothing is asserted before the release, which a failed assertion would skip. */
	disable_err = bt_disable();
	(void)atomic_set(&keygen.hold, 1);
	enable_err = bt_enable(NULL);
	submit_ret = submit(&req.work);
	done_err = k_sem_take(&req.done, ECC_TIMEOUT);
	entered_err = k_sem_take(&keygen.entered, ECC_TIMEOUT);
	keygen_release();
	settle();

	zassert_ok(disable_err);
	zassert_ok(enable_err);
	zassert_equal(submit_ret, 1, "Work item not queued");
	zassert_ok(done_err, "OOB data request waited on the workqueue");
	zassert_ok(entered_err, "No key generation");
	zassert_equal(req.err, -EAGAIN, "OOB data: %d", req.err);
}

static ZTEST(host_ecc_context, test_oob_data_on_bt_workq_without_key)
{
	oob_data_on_workq_without_key(bt_work_submit);
}

static ZTEST(host_ecc_context, test_oob_data_on_system_workq_without_key)
{
	Z_TEST_SKIP_IFDEF(CONFIG_BT_LONG_WQ);

	oob_data_on_workq_without_key(k_work_submit);
}

/* OOB data asked for after a new key has been published but before SMP has been told is made with
 * that key, and the key stays.
 */
static ZTEST(host_ecc_context, test_oob_data_while_pub_key_delivered)
{
	static struct bt_pub_key_cb cb = { .func = hold_delivery };
	int start_err[OOB_THREADS];
	int join_err[OOB_THREADS];
	struct bt_le_oob oob;
	int entered_err[2];
	int disable_err;
	int enable_err;
	int gen_err;
	int oob_err;

	k_sem_init(&delivery.entered, 0, 1);
	k_sem_init(&delivery.release, 0, 1);

	disable_err = bt_disable();
	enable_err = bt_enable(NULL);
	zassert_ok(disable_err);
	zassert_ok(enable_err);

	/* The first caller requests a new key and waits for it, and the delivery of the key is
	 * held after its publication. Nothing is asserted before the releases, which a failed
	 * assertion would skip.
	 */
	(void)atomic_set(&keygen.hold, 1);
	start_err[0] = oob_start(0);
	entered_err[0] = k_sem_take(&keygen.entered, ECC_TIMEOUT);
	gen_err = bt_pub_key_gen(&cb);
	keygen_release();
	entered_err[1] = k_sem_take(&delivery.entered, ECC_TIMEOUT);

	/* The second caller asks while the delivery is held */
	start_err[1] = oob_start(1);
	run_other_threads();
	k_sem_give(&delivery.release);

	for (size_t i = 0; i < OOB_THREADS; i++) {
		join_err[i] = k_thread_join(&oob_threads[i], ECC_TIMEOUT);
	}

	settle();

	zassert_ok(entered_err[0], "No key generation");
	zassert_ok(gen_err);
	zassert_ok(entered_err[1], "Public key not delivered");

	for (size_t i = 0; i < OOB_THREADS; i++) {
		zassert_ok(start_err[i], "OOB thread %zu already started", i);
		zassert_ok(join_err[i]);
		zassert_ok(oob_results[i].err, "OOB data %zu: %d", i, oob_results[i].err);
	}

	zassert_not_null(bt_pub_key_get(), "No public key published");
	zassert_mem_equal(bt_pub_key_get(), delivery.key, BT_PUB_KEY_LEN,
			  "Published public key replaced");

	oob_err = bt_le_oob_get_local(BT_ID_DEFAULT, &oob);
	zassert_ok(oob_err);

	for (size_t i = 0; i < OOB_THREADS; i++) {
		zassert_mem_equal(oob_results[i].oob.le_sc_data.c, oob.le_sc_data.c,
				  sizeof(oob.le_sc_data.c),
				  "OOB data %zu made with another public key", i);
	}
}

/* smp.c is built with its bt_pub_key_get() calls renamed to this function (see CMakeLists.txt):
 * when armed for a thread and there is no key, the key is generated and delivered before SMP gets
 * the NULL it read in that thread.
 */
static struct {
	atomic_t armed;
	k_tid_t thread;
} delivery_after_get;

const uint8_t *test_bt_pub_key_get(void);

const uint8_t *test_bt_pub_key_get(void)
{
	const uint8_t *key = bt_pub_key_get();

	if (key == NULL && delivery_after_get.thread == k_current_get()) {
		if (atomic_cas(&delivery_after_get.armed, 1, 0)) {
			keygen_release();
			run_other_threads();
		}
	}

	return key;
}

#define CONN_HANDLE 0x0001U

static struct bt_conn *test_conn;
/* The handle of the connection that the injected events and PDUs belong to */
static uint16_t conn_handle = CONN_HANDLE;
static K_SEM_DEFINE(connected_sem, 0, 1);
static K_SEM_DEFINE(disconnected_sem, 0, 1);

static void connected_cb(struct bt_conn *conn, uint8_t err)
{
	if (err == 0U) {
		test_conn = bt_conn_ref(conn);
	}

	k_sem_give(&connected_sem);
}

static void disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(reason);

	k_sem_give(&disconnected_sem);
}

BT_CONN_CB_DEFINE(test_conn_cb) = {
	.connected = connected_cb,
	.disconnected = disconnected_cb,
};

static const bt_addr_le_t peer_addr = {
	.type = BT_ADDR_LE_PUBLIC,
	.a = { .val = { 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6 } },
};

static void inject_conn_complete(uint8_t role)
{
	struct net_buf *buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	struct bt_hci_evt_le_meta_event *mev;
	struct bt_hci_evt_le_conn_complete *cc;

	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*mev) + sizeof(*cc));
	mev = net_buf_add(buf, sizeof(*mev));
	cc = net_buf_add(buf, sizeof(*cc));

	mev->subevent = BT_HCI_EVT_LE_CONN_COMPLETE;
	cc->status = BT_HCI_ERR_SUCCESS;
	cc->handle = sys_cpu_to_le16(conn_handle);
	cc->role = role;
	bt_addr_le_copy(&cc->peer_addr, &peer_addr);
	cc->peer_addr.a.val[0] += (uint8_t)(conn_handle - CONN_HANDLE);
	cc->interval = sys_cpu_to_le16(24U);
	cc->latency = 0U;
	cc->supv_timeout = sys_cpu_to_le16(400U);
	cc->clock_accuracy = 0U;

	bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
}

static void inject_disconn_complete(void)
{
	struct net_buf *buf = bt_buf_get_evt(BT_HCI_EVT_DISCONN_COMPLETE, false, K_FOREVER);
	struct bt_hci_evt_disconn_complete *dc;

	evt_create(buf, BT_HCI_EVT_DISCONN_COMPLETE, sizeof(*dc));
	dc = net_buf_add(buf, sizeof(*dc));
	dc->status = BT_HCI_ERR_SUCCESS;
	dc->handle = sys_cpu_to_le16(conn_handle);
	dc->reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;

	bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
}

/* The central starts the encryption with the key of a pairing */
static void inject_ltk_request(void)
{
	struct net_buf *buf = bt_buf_get_evt(BT_HCI_EVT_LE_META_EVENT, false, K_FOREVER);
	struct bt_hci_evt_le_ltk_request *req;
	struct bt_hci_evt_le_meta_event *mev;

	evt_create(buf, BT_HCI_EVT_LE_META_EVENT, sizeof(*mev) + sizeof(*req));
	mev = net_buf_add(buf, sizeof(*mev));
	mev->subevent = BT_HCI_EVT_LE_LTK_REQUEST;
	req = net_buf_add(buf, sizeof(*req));
	(void)memset(req, 0, sizeof(*req));
	req->handle = sys_cpu_to_le16(conn_handle);

	bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
}

/* An SMP PDU from the central */
static void inject_smp(uint8_t code, const void *data, uint16_t len)
{
	struct net_buf *buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	struct bt_hci_acl_hdr *hdr;

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->handle = sys_cpu_to_le16(bt_acl_handle_pack(conn_handle, BT_ACL_START));
	hdr->len = sys_cpu_to_le16(4U + 1U + len);
	net_buf_add_le16(buf, 1U + len);
	net_buf_add_le16(buf, BT_L2CAP_CID_SMP);
	net_buf_add_u8(buf, code);
	(void)net_buf_add_mem(buf, data, len);

	bt_hci_recv(DEVICE_DT_GET(DT_DRV_INST(0)), buf);
}

/* Waits for the host to send an SMP PDU with the given code */
static bool smp_sent(uint8_t code)
{
	for (int i = 0; i < 10 && !atomic_test_bit(&smp_tx.codes, code); i++) {
		(void)k_sem_take(&smp_tx.sent, K_MSEC(10));
	}

	return atomic_test_bit(&smp_tx.codes, code);
}

/* The Core Specification debug public key, X and Y little-endian, as the
 * central's key
 */
static const uint8_t central_pkey[BT_PUB_KEY_LEN] = {
	0xe6, 0x9d, 0x35, 0x0e, 0x48, 0x01, 0x03, 0xcc,
	0xdb, 0xfd, 0xf4, 0xac, 0x11, 0x91, 0xf4, 0xef,
	0xb9, 0xa5, 0xf9, 0xe9, 0xa7, 0x83, 0x2c, 0x5e,
	0x2c, 0xbe, 0x97, 0xf2, 0xd2, 0x03, 0xb0, 0x20,
	0x8b, 0xd2, 0x89, 0x15, 0xd0, 0x8e, 0x1c, 0x74,
	0x24, 0x30, 0xed, 0x8f, 0xc2, 0x45, 0x63, 0x76,
	0x5c, 0x15, 0x52, 0x5a, 0xbf, 0x9a, 0x32, 0x63,
	0x6d, 0xeb, 0x2a, 0x65, 0x49, 0x9c, 0x80, 0xdc,
};

/* LE Secure Connections Just Works, no bonding */
static const struct bt_smp_pairing pairing_req = {
	.io_capability = BT_SMP_IO_NO_INPUT_OUTPUT,
	.oob_flag = BT_SMP_OOB_NOT_PRESENT,
	.auth_req = BT_SMP_AUTH_SC,
	.max_key_size = BT_SMP_MAX_ENC_KEY_SIZE,
};

struct pairing_errs {
	int disable;
	int enable;
	int adv;
	int sec;
};

static void pairing_reset(void)
{
	k_sem_init(&smp_tx.sent, 0, K_SEM_MAX_LIMIT);
	atomic_clear(&smp_tx.codes);
	(void)atomic_clear(&smp_tx.fail_cnt);
	(void)memset(smp_tx.pkey, 0, sizeof(smp_tx.pkey));
	smp_tx.len = 0U;
	test_conn = NULL;
}

/* Gets connected as peripheral and starts the security procedure */
static void pairing_connect(struct pairing_errs *errs)
{
	errs->adv = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0, NULL, 0);
	inject_conn_complete(BT_HCI_ROLE_PERIPHERAL);
	(void)k_sem_take(&connected_sem, ECC_TIMEOUT);

	errs->sec =
		(test_conn != NULL) ? bt_conn_set_security(test_conn, BT_SECURITY_L2) : -ENOTCONN;
}

/* Re-enables, which leaves no key and holds its generation, then connects */
static void pairing_start(struct pairing_errs *errs)
{
	pairing_reset();

	errs->disable = bt_disable();
	atomic_set(&keygen.hold, 1);
	errs->enable = bt_enable(NULL);
	pairing_connect(errs);
}

static void pairing_end(void)
{
	settle();

	if (test_conn != NULL) {
		(void)bt_conn_disconnect(test_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		inject_disconn_complete();
		(void)k_sem_take(&disconnected_sem, ECC_TIMEOUT);
		bt_conn_unref(test_conn);
		test_conn = NULL;
	}
}

static void pairing_assert_ok(const struct pairing_errs *errs)
{
	zassert_ok(errs->disable);
	zassert_ok(errs->enable);
	zassert_ok(errs->adv);
	zassert_ok(errs->sec);
}

static void pairing_assert_started(const struct pairing_errs *errs)
{
	pairing_assert_ok(errs);
	zassert_true(atomic_test_bit(&smp_tx.codes, BT_SMP_CMD_SECURITY_REQUEST),
		     "No Security Request sent");
}

/* A security procedure of a peripheral needs no key until the central starts a pairing. A pairing
 * that reaches the public key exchange before the key is there waits for it instead of sending the
 * one of the previous enable.
 */
static ZTEST(host_ecc_context, test_pairing_waits_for_pub_key)
{
	struct pairing_errs errs;
	const uint8_t *key;
	bool requested_early;
	bool pkey_sent;

	/* With the generation on the system workqueue, holding it also holds
	 * the link, and the key is there before the public key exchange.
	 */
	Z_TEST_SKIP_IFNDEF(CONFIG_BT_LONG_WQ);

	/* Nothing is asserted before the end of the pairing, which a failed
	 * assertion would skip.
	 */
	pairing_start(&errs);
	run_other_threads();
	requested_early = (k_sem_count_get(&keygen.entered) != 0U);

	inject_smp(BT_SMP_CMD_PAIRING_REQ, &pairing_req, sizeof(pairing_req));
	inject_smp(BT_SMP_CMD_PUBLIC_KEY, central_pkey, sizeof(central_pkey));
	k_sleep(K_MSEC(10));

	keygen_release();
	settle();
	pkey_sent = smp_sent(BT_SMP_CMD_PUBLIC_KEY);

	key = bt_pub_key_get();
	pairing_end();

	pairing_assert_started(&errs);
	zassert_false(requested_early, "Public key generated before the pairing");
	zassert_true(atomic_test_bit(&smp_tx.codes, BT_SMP_CMD_PAIRING_RSP),
		     "No Pairing Response sent");
	zassert_true(pkey_sent, "Public key not sent");
	zassert_not_null(key, "No public key published");
	zassert_mem_equal(smp_tx.pkey, key, BT_PUB_KEY_LEN, "Another public key sent");
	zassert_false(atomic_test_bit(&smp_tx.codes, BT_SMP_CMD_PAIRING_FAIL), "Pairing failed");
}

/* A key generated after bt_disable(), by a request that crossed it, is kept by
 * the next bt_enable() with the no-reset quirk, without a callback to SMP. A
 * pairing uses that key instead of waiting for another one.
 */
static ZTEST(host_ecc_context, test_pairing_with_pub_key_from_before_enable)
{
	static struct bt_pub_key_cb cb = { .func = record_pub_key };
	struct pairing_errs errs;
	const uint8_t *key;
	bool pkey_sent;
	int gen_err;

	pairing_reset();

	errs.disable = bt_disable();
	gen_err = bt_pub_key_gen(&cb);
	settle();
	errs.enable = bt_enable(NULL);
	pairing_connect(&errs);

	inject_smp(BT_SMP_CMD_PAIRING_REQ, &pairing_req, sizeof(pairing_req));
	inject_smp(BT_SMP_CMD_PUBLIC_KEY, central_pkey, sizeof(central_pkey));
	pkey_sent = smp_sent(BT_SMP_CMD_PUBLIC_KEY);

	key = bt_pub_key_get();
	pairing_end();

	zassert_ok(gen_err);
	zassert_true(seen.key, "No key generated after the disable");
	pairing_assert_started(&errs);
	zassert_true(pkey_sent, "Public key not sent");
	zassert_not_null(key, "No public key published");
	zassert_mem_equal(smp_tx.pkey, key, BT_PUB_KEY_LEN, "Another public key sent");
}

/* Sends the Pairing Request and the public key of the central, and gets the key sent back */
static bool pairing_exchange_pub_keys(uint8_t key[BT_PUB_KEY_LEN])
{
	bool sent;

	inject_smp(BT_SMP_CMD_PAIRING_REQ, &pairing_req, sizeof(pairing_req));
	settle();
	inject_smp(BT_SMP_CMD_PUBLIC_KEY, central_pkey, sizeof(central_pkey));
	settle();
	sent = smp_sent(BT_SMP_CMD_PUBLIC_KEY);

	(void)memcpy(key, smp_tx.pkey, BT_PUB_KEY_LEN);
	(void)atomic_clear(&smp_tx.codes);

	return sent;
}

static void pairing_fail_by_peer(void)
{
	static const struct bt_smp_pairing_fail fail = {
		.reason = BT_SMP_ERR_UNSPECIFIED,
	};

	inject_smp(BT_SMP_CMD_PAIRING_FAIL, &fail, sizeof(fail));
	settle();
}

/* A pairing fails when no key can be generated for it, instead of waiting for the SMP timeout */
static ZTEST(host_ecc_context, test_pairing_fails_without_pub_key)
{
	uint8_t key[BT_PUB_KEY_LEN];
	struct pairing_errs errs;
	bool fail_sent;
	bool pkey_sent[2];

	/* Nothing is asserted before the end of the pairing, which a failed
	 * assertion would skip.
	 */
	pairing_start(&errs);
	keygen_release();
	(void)atomic_set(&keygen.fail, 1);
	inject_smp(BT_SMP_CMD_PAIRING_REQ, &pairing_req, sizeof(pairing_req));
	/* The generation fails before the public key exchange, which requests the key again */
	run_other_threads();
	inject_smp(BT_SMP_CMD_PUBLIC_KEY, central_pkey, sizeof(central_pkey));
	fail_sent = smp_sent(BT_SMP_CMD_PAIRING_FAIL);
	pkey_sent[0] = atomic_test_bit(&smp_tx.codes, BT_SMP_CMD_PUBLIC_KEY);

	(void)atomic_clear(&keygen.fail);
	pkey_sent[1] = pairing_exchange_pub_keys(key);

	pairing_end();

	pairing_assert_ok(&errs);
	zassert_true(fail_sent, "No Pairing Failed sent");
	zassert_false(pkey_sent[0], "Public key sent without a key");
	zassert_true(pkey_sent[1], "Public key of the second pairing not sent");
}

/* Each pairing uses a new key, also after one that the peer ended with Pairing Failed or by
 * starting the encryption too early. Pairings that overlap use the same key, which stays until the
 * last of them ends.
 */
static ZTEST(host_ecc_context, test_new_pub_key_after_pairing)
{
	uint8_t keys[4][BT_PUB_KEY_LEN];
	struct pairing_errs errs[2];
	struct bt_conn *first_conn;
	bool pkey_sent[4];
	bool kept_in_use;
	bool dropped;

	/* Nothing is asserted before the end of the pairings, which a failed
	 * assertion would skip.
	 */
	pairing_start(&errs[0]);
	keygen_release();
	pkey_sent[0] = pairing_exchange_pub_keys(keys[0]);
	pairing_fail_by_peer();
	pkey_sent[1] = pairing_exchange_pub_keys(keys[1]);
	inject_ltk_request();
	settle();
	pkey_sent[2] = pairing_exchange_pub_keys(keys[2]);

	/* The pairing of a second connection starts and ends during that of the first */
	first_conn = test_conn;
	conn_handle++;
	errs[1] = errs[0];
	pairing_connect(&errs[1]);
	pkey_sent[3] = pairing_exchange_pub_keys(keys[3]);
	pairing_end();
	kept_in_use = (bt_pub_key_get() != NULL);

	conn_handle--;
	test_conn = first_conn;
	pairing_fail_by_peer();
	dropped = (bt_pub_key_get() == NULL);
	pairing_end();

	pairing_assert_ok(&errs[0]);
	pairing_assert_ok(&errs[1]);
	ARRAY_FOR_EACH(pkey_sent, i) {
		zassert_true(pkey_sent[i], "Public key %zu not sent", i);
	}
	zassert_false(util_memeq(keys[0], keys[1], sizeof(keys[0])),
		      "Public key used again after Pairing Failed");
	zassert_false(util_memeq(keys[1], keys[2], sizeof(keys[1])),
		      "Public key used again after an LTK request");
	zassert_mem_equal(keys[2], keys[3], sizeof(keys[2]), "Public key replaced while in use");
	zassert_true(kept_in_use, "Public key dropped while in use");
	zassert_true(dropped, "Public key kept after the last pairing");
}

static K_SEM_DEFINE(pairing_confirm_sem, 0, 1);

static void pairing_confirm_cb(struct bt_conn *conn)
{
	ARG_UNUSED(conn);

	k_sem_give(&pairing_confirm_sem);
}

static void auth_cancel_cb(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
}

static int passkey_cancel_err;

static void passkey_entry_cancel_cb(struct bt_conn *conn)
{
	passkey_cancel_err = bt_conn_auth_cancel(conn);
}

/* A pairing that the application cancels when asked for the passkey, which is in the middle of the
 * public key exchange, ends there: the peer gets a single Pairing Failed.
 */
static ZTEST(host_ecc_context, test_pairing_cancelled_in_passkey_entry)
{
	static const struct bt_conn_auth_cb auth_cb = {
		.passkey_entry = passkey_entry_cancel_cb,
		.cancel = auth_cancel_cb,
	};
	static const struct bt_smp_pairing passkey_req = {
		.io_capability = BT_SMP_IO_DISPLAY_ONLY,
		.oob_flag = BT_SMP_OOB_NOT_PRESENT,
		.auth_req = BT_SMP_AUTH_SC | BT_SMP_AUTH_MITM,
		.max_key_size = BT_SMP_MAX_ENC_KEY_SIZE,
	};
	struct pairing_errs errs;
	atomic_val_t fail_cnt;
	int auth_err[2];

	/* Nothing is asserted before the end of the pairing, which a failed
	 * assertion would skip.
	 */
	passkey_cancel_err = -EAGAIN;
	auth_err[0] = bt_conn_auth_cb_register(&auth_cb);
	pairing_start(&errs);
	keygen_release();
	inject_smp(BT_SMP_CMD_PAIRING_REQ, &passkey_req, sizeof(passkey_req));
	settle();
	inject_smp(BT_SMP_CMD_PUBLIC_KEY, central_pkey, sizeof(central_pkey));
	settle();
	run_other_threads();
	fail_cnt = atomic_get(&smp_tx.fail_cnt);

	pairing_end();
	auth_err[1] = bt_conn_auth_cb_register(NULL);

	zassert_ok(auth_err[0]);
	zassert_ok(auth_err[1]);
	pairing_assert_ok(&errs);
	zassert_ok(passkey_cancel_err, "Pairing not cancelled: %d", passkey_cancel_err);
	zassert_equal(fail_cnt, 1, "%ld Pairing Failed sent", (long)fail_cnt);
}

/* As central, a Just Works pairing that the peripheral requested and that the
 * application confirms while the key is generated sends the key once it is
 * there, also when the key arrives during the confirmation. The confirmation
 * exists only with legacy pairing enabled.
 */
static ZTEST(host_ecc_context, test_pairing_confirm_during_pub_key_delivery)
{
	static const struct bt_conn_auth_cb auth_cb = {
		.pairing_confirm = pairing_confirm_cb,
		.cancel = auth_cancel_cb,
	};
	static const struct bt_smp_security_request sec_req = {
		.auth_req = BT_SMP_AUTH_SC,
	};
	struct bt_conn *conn = NULL;
	const uint8_t *key;
	int confirm_requested;
	int confirm_err;
	int disable_err;
	int enable_err;
	int auth_err;
	int conn_err;
	bool pkey_sent;

	Z_TEST_SKIP_IFDEF(CONFIG_BT_SMP_SC_PAIR_ONLY);

	pairing_reset();
	k_sem_reset(&pairing_confirm_sem);

	/* Nothing is asserted before the end of the pairing, which a failed
	 * assertion would skip.
	 */
	disable_err = bt_disable();
	atomic_set(&keygen.hold, 1);
	enable_err = bt_enable(NULL);
	auth_err = bt_conn_auth_cb_register(&auth_cb);
	conn_err = bt_conn_le_create(&peer_addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT,
				     &conn);
	if (conn_err == 0) {
		inject_conn_complete(BT_HCI_ROLE_CENTRAL);
		(void)k_sem_take(&connected_sem, ECC_TIMEOUT);
		bt_conn_unref(conn);
	}

	inject_smp(BT_SMP_CMD_SECURITY_REQUEST, &sec_req, sizeof(sec_req));
	inject_smp(BT_SMP_CMD_PAIRING_RSP, &pairing_req, sizeof(pairing_req));
	confirm_requested = k_sem_take(&pairing_confirm_sem, ECC_TIMEOUT);

	delivery_after_get.thread = k_current_get();
	(void)atomic_set(&delivery_after_get.armed, 1);
	confirm_err = (test_conn != NULL) ? bt_conn_auth_pairing_confirm(test_conn) : -ENOTCONN;
	(void)atomic_clear(&delivery_after_get.armed);
	keygen_release();
	settle();
	pkey_sent = smp_sent(BT_SMP_CMD_PUBLIC_KEY);

	key = bt_pub_key_get();
	pairing_end();
	(void)bt_conn_auth_cb_register(NULL);

	zassert_ok(disable_err);
	zassert_ok(enable_err);
	zassert_ok(auth_err);
	zassert_ok(conn_err);
	zassert_ok(confirm_requested, "Pairing confirmation not requested");
	zassert_ok(confirm_err);
	zassert_true(pkey_sent, "Public key not sent");
	zassert_not_null(key, "No public key published");
	zassert_mem_equal(smp_tx.pkey, key, BT_PUB_KEY_LEN, "Another public key sent");
}
