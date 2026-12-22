/*
 * Copyright (c) 2017 Nordic Semiconductor ASA
 * Copyright (c) 2015 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util_macro.h>
#include <psa/crypto.h>
#include <psa/crypto_struct.h>
#include <psa/crypto_types.h>
#include <psa/crypto_values.h>

#include "common/long_wq.h"
#include "ecc.h"
#include "hci_core.h"

#define LOG_LEVEL CONFIG_BT_HCI_CORE_LOG_LEVEL
LOG_MODULE_REGISTER(bt_ecc);

static uint8_t pub_key[BT_PUB_KEY_LEN];
static sys_slist_t pub_key_cb_slist;
static bt_dh_key_cb_t dh_key_cb;

/* Incremented by bt_pub_key_hci_disrupted() under the host lock. A public
 * key generation that was in flight at that point publishes nothing when it
 * completes: the disruption completed the callbacks registered with it, and
 * any request made since has re-queued the work item.
 */
static uint32_t pub_key_disruptions;

enum {
	/* A public key was requested and has not been delivered yet */
	PENDING_PUB_KEY,

	/* A DH Key was requested and has not been delivered yet */
	PENDING_DHKEY,

	/* The key generation has completed, and pub_key and ecc.err hold its
	 * result until pub_key_ready() delivers it, independently of
	 * DHKEY_READY
	 */
	PUB_KEY_READY,

	/* The DH Key calculation has completed, and ecc.dhkey_be and ecc.err
	 * hold its result until dh_key_ready() delivers it, independently of
	 * PUB_KEY_READY
	 */
	DHKEY_READY,

	/* Total number of flags - must be at the end of the enum */
	NUM_FLAGS,
};

static ATOMIC_DEFINE(flags, NUM_FLAGS);

static struct {
	uint8_t private_key_be[BT_PRIV_KEY_LEN];

	/* Remote public key of the pending DH key request, little-endian as the
	 * requester has it. It is not copied: the requester keeps it until the
	 * worker has taken it or the requester has released it, see
	 * bt_dh_key_gen() and bt_dh_key_gen_release().
	 */
	const uint8_t *remote_pk_le;

	/* DH Key of the completed calculation, big-endian as the crypto API
	 * gives it, valid while DHKEY_READY is set
	 */
	uint8_t dhkey_be[BT_DH_KEY_LEN];

	/* Result of the completed operation, valid while PUB_KEY_READY or
	 * DHKEY_READY is set
	 */
	int err;
} ecc;

/* based on Core Specification 4.2 Vol 3. Part H 2.3.5.6.1 */
static const uint8_t debug_private_key_be[BT_PRIV_KEY_LEN] = {
	0x3f, 0x49, 0xf6, 0xd4, 0xa3, 0xc5, 0x5f, 0x38,
	0x74, 0xc9, 0xb3, 0xe3, 0xd2, 0x10, 0x3f, 0x50,
	0x4a, 0xff, 0x60, 0x7b, 0xeb, 0x40, 0xb7, 0x99,
	0x58, 0x99, 0xb8, 0xa6, 0xcd, 0x3c, 0x1a, 0xbd,
};

static const uint8_t debug_public_key[BT_PUB_KEY_LEN] = {
	/* X */
	0xe6, 0x9d, 0x35, 0x0e, 0x48, 0x01, 0x03, 0xcc,
	0xdb, 0xfd, 0xf4, 0xac, 0x11, 0x91, 0xf4, 0xef,
	0xb9, 0xa5, 0xf9, 0xe9, 0xa7, 0x83, 0x2c, 0x5e,
	0x2c, 0xbe, 0x97, 0xf2, 0xd2, 0x03, 0xb0, 0x20,
	/* Y */
	0x8b, 0xd2, 0x89, 0x15, 0xd0, 0x8e, 0x1c, 0x74,
	0x24, 0x30, 0xed, 0x8f, 0xc2, 0x45, 0x63, 0x76,
	0x5c, 0x15, 0x52, 0x5a, 0xbf, 0x9a, 0x32, 0x63,
	0x6d, 0xeb, 0x2a, 0x65, 0x49, 0x9c, 0x80, 0xdc
};

bool bt_pub_key_is_debug(uint8_t *cmp_pub_key)
{
	return memcmp(cmp_pub_key, debug_public_key, BT_PUB_KEY_LEN) == 0;
}

/* Copy the X and Y coordinates of a public key, reversing the byte order of
 * each: from the little-endian of the Bluetooth specification to the big-endian
 * of the crypto API, or back.
 */
static void pub_key_swap_coords(uint8_t dst[BT_PUB_KEY_LEN], const uint8_t src[BT_PUB_KEY_LEN])
{
	sys_memcpy_swap(dst, src, BT_PUB_KEY_COORD_LEN);
	sys_memcpy_swap(&dst[BT_PUB_KEY_COORD_LEN], &src[BT_PUB_KEY_COORD_LEN],
			BT_PUB_KEY_COORD_LEN);
}

bool bt_pub_key_is_valid(const uint8_t key[BT_PUB_KEY_LEN])
{
	uint8_t key_be[BT_PUB_KEY_LEN + 1];
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t ret;
	psa_key_id_t handle;

	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDH);

	/* PSA expects secp256r1 public key to start with a predefined 0x04 byte */
	key_be[0] = 0x04;
	pub_key_swap_coords(&key_be[1], key);

	ret = psa_import_key(&attr, key_be, sizeof(key_be), &handle);
	psa_reset_key_attributes(&attr);

	if (ret == PSA_SUCCESS) {
		psa_destroy_key(handle);
		return true;
	}

	LOG_ERR("psa_import_key() returned status %d", ret);
	return false;
}

static void set_key_attributes(psa_key_attributes_t *attr)
{
	psa_set_key_type(attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(attr, 256);
	psa_set_key_usage_flags(attr, PSA_KEY_USAGE_EXPORT | PSA_KEY_USAGE_DERIVE);
	psa_set_key_algorithm(attr, PSA_ALG_ECDH);
}

static void pub_key_work_submit(void);

static void pub_key_ready(void)
{
	struct bt_pub_key_cb *cb, *next;
	sys_slist_t cbs;
	int err;

	/* Publish the key, detach the registered callbacks and clear the
	 * pending state under the host lock, then invoke the callbacks
	 * without it, so that the lock is never held across application
	 * callbacks.
	 */
	bt_dev_lock();

	if (!atomic_test_and_clear_bit(flags, PUB_KEY_READY)) {
		/* None generated, or disrupted since: the disruption
		 * completed the registered callbacks.
		 */
		bt_dev_unlock();
		return;
	}

	/* generate_pub_key() has written the key to pub_key */
	err = ecc.err;
	if (err == 0) {
		atomic_set_bit(bt_dev.flags, BT_DEV_HAS_PUB_KEY);
	}

	cbs = pub_key_cb_slist;
	sys_slist_init(&pub_key_cb_slist);
	atomic_clear_bit(flags, PENDING_PUB_KEY);
	bt_dev_unlock();

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&cbs, cb, next, node) {
		if (cb->func != NULL) {
			cb->func(err != 0 ? NULL : pub_key);
		}
	}
}

static void dh_key_ready(void)
{
	uint8_t dhkey[BT_DH_KEY_LEN];
	bool pub_key_requested;
	bt_dh_key_cb_t cb;
	int err;

	/* Take the callback and the result and clear the pending state under
	 * the host lock, then invoke the callback without it.
	 */
	bt_dev_lock();

	if (!atomic_test_and_clear_bit(flags, DHKEY_READY)) {
		bt_dev_unlock();
		return;
	}

	cb = dh_key_cb;
	dh_key_cb = NULL;
	err = ecc.err;
	if (err == 0) {
		sys_memcpy_swap(dhkey, ecc.dhkey_be, sizeof(ecc.dhkey_be));
	}
	atomic_clear_bit(flags, PENDING_DHKEY);
	/* A public key requested during the calculation waited for it */
	pub_key_requested = atomic_test_bit(flags, PENDING_PUB_KEY);
	bt_dev_unlock();

	if (pub_key_requested) {
		pub_key_work_submit();
	}

	if (cb != NULL) {
		cb(err != 0 ? NULL : dhkey);
	}
}

/* SMP continues pairing from the callbacks, so they run on the Bluetooth
 * workqueue, serialized with the rest of SMP.
 */
static void ecc_ready(struct k_work *work)
{
	ARG_UNUSED(work);

	pub_key_ready();
	dh_key_ready();
}

static K_WORK_DEFINE(ecc_ready_work, ecc_ready);

static void ecc_ready_submit(void)
{
	int err;

	err = bt_work_submit(&ecc_ready_work);
	if (err < 0) {
		LOG_ERR("Could not submit ecc_ready_work: %d", err);
	}
}

static void generate_pub_key(struct k_work *work)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id;
	uint8_t tmp_pub_key_buf[BT_PUB_KEY_LEN + 1];
	size_t tmp_len;
	uint32_t disruptions;
	int err;
	psa_status_t ret;

	ARG_UNUSED(work);

	bt_dev_lock();

	if (!atomic_test_bit(flags, PENDING_PUB_KEY) || atomic_test_bit(flags, PUB_KEY_READY)) {
		/* No request left to answer: queued again by a request made
		 * while the previous run was in progress, which that run has
		 * answered.
		 */
		bt_dev_unlock();
		return;
	}

	if (atomic_test_bit(flags, PENDING_DHKEY)) {
		/* dh_key_ready() starts the generation once the calculation,
		 * which shares the key storage, has been delivered.
		 */
		bt_dev_unlock();
		return;
	}

	disruptions = pub_key_disruptions;
	bt_dev_unlock();

	set_key_attributes(&attr);

	ret = psa_generate_key(&attr, &key_id);
	if (ret != PSA_SUCCESS) {
		LOG_ERR("Failed to generate ECC key %d", ret);
		err = BT_HCI_ERR_UNSPECIFIED;
		goto done;
	}

	ret = psa_export_public_key(key_id, tmp_pub_key_buf, sizeof(tmp_pub_key_buf), &tmp_len);
	if (ret != PSA_SUCCESS) {
		LOG_ERR("Failed to export ECC public key %d", ret);
		err = BT_HCI_ERR_UNSPECIFIED;
		goto destroy;
	}
	ret = psa_export_key(key_id, ecc.private_key_be, BT_PRIV_KEY_LEN, &tmp_len);
	if (ret != PSA_SUCCESS) {
		LOG_ERR("Failed to export ECC private key %d", ret);
		err = BT_HCI_ERR_UNSPECIFIED;
		goto destroy;
	}

	err = 0;

destroy:
	/* Also when exporting failed: the key would occupy its slot for good */
	ret = psa_destroy_key(key_id);
	if (ret != PSA_SUCCESS) {
		LOG_ERR("Failed to destroy ECC key ID %d", ret);
		err = BT_HCI_ERR_UNSPECIFIED;
	}

done:
	bt_dev_lock();

	if (disruptions != pub_key_disruptions) {
		/* Disrupted while in flight: the disruption completed the
		 * registered callbacks, and any request made since has
		 * re-queued this work item, so leave the list and the
		 * pending state to that run.
		 */
		bt_dev_unlock();
		return;
	}

	if (err == 0) {
		/* secp256r1 PSA exported public key has an extra 0x04
		 * predefined byte at the beginning of the buffer which is not
		 * part of the coordinates, so it is skipped. pub_key_ready()
		 * publishes it.
		 */
		pub_key_swap_coords(pub_key, &tmp_pub_key_buf[1]);
	}

	ecc.err = err;
	atomic_set_bit(flags, PUB_KEY_READY);
	bt_dev_unlock();

	ecc_ready_submit();
}

K_WORK_DEFINE(pub_key_work, generate_pub_key);

static void pub_key_work_submit(void)
{
	int err;

	if (IS_ENABLED(CONFIG_BT_LONG_WQ)) {
		err = bt_long_wq_submit(&pub_key_work);
	} else {
		err = k_work_submit(&pub_key_work);
	}

	if (err < 0) {
		LOG_ERR("Could not submit pub_key_work: %d", err);
	}
}

static void generate_dh_key(struct k_work *work)
{
	const uint8_t *remote_pk_le;
	int err;

	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id;
	psa_status_t ret;
	/* PSA expects secp256r1 public key to start with a predefined 0x04 byte
	 * at the beginning the buffer.
	 */
	uint8_t tmp_pub_key_buf[BT_PUB_KEY_LEN + 1] = { 0x04 };
	size_t tmp_len;

	ARG_UNUSED(work);

	/* Take the remote key, converting X and Y from little-endian to the
	 * big-endian of the crypto API, unless the requester has released it
	 * and may already have changed it.
	 */
	bt_dev_lock();
	remote_pk_le = ecc.remote_pk_le;
	ecc.remote_pk_le = NULL;
	if (remote_pk_le != NULL) {
		pub_key_swap_coords(&tmp_pub_key_buf[1], remote_pk_le);
	}
	bt_dev_unlock();

	if (remote_pk_le == NULL) {
		err = -ECANCELED;
		goto exit;
	}

	set_key_attributes(&attr);

	const uint8_t *priv_key = (IS_ENABLED(CONFIG_BT_USE_DEBUG_KEYS) ?
				   debug_private_key_be :
				   ecc.private_key_be);
	ret = psa_import_key(&attr, priv_key, BT_PRIV_KEY_LEN, &key_id);
	if (ret != PSA_SUCCESS) {
		err = -EIO;
		LOG_ERR("Failed to import the private key for key agreement %d", ret);
		goto exit;
	}

	ret = psa_raw_key_agreement(PSA_ALG_ECDH, key_id, tmp_pub_key_buf, sizeof(tmp_pub_key_buf),
				    ecc.dhkey_be, BT_DH_KEY_LEN, &tmp_len);
	if (ret != PSA_SUCCESS) {
		err = -EIO;
		LOG_ERR("Raw key agreement failed %d", ret);
		goto destroy;
	}

	err = 0;

destroy:
	/* Also when the key agreement failed: the key would occupy its slot for good */
	ret = psa_destroy_key(key_id);
	if (ret != PSA_SUCCESS) {
		LOG_ERR("Failed to destroy the key %d", ret);
		err = -EIO;
	}

exit:
	bt_dev_lock();
	ecc.err = err;
	atomic_set_bit(flags, DHKEY_READY);
	bt_dev_unlock();

	ecc_ready_submit();
}

K_WORK_DEFINE(dh_key_work, generate_dh_key);

int bt_pub_key_gen(struct bt_pub_key_cb *new_cb)
{
	struct bt_pub_key_cb *cb;
	bool start;

	if (IS_ENABLED(CONFIG_BT_USE_DEBUG_KEYS)) {
		atomic_set_bit(bt_dev.flags, BT_DEV_HAS_PUB_KEY);
		__ASSERT_NO_MSG(new_cb->func != NULL);
		new_cb->func(debug_public_key);
		return 0;
	}

	if (!new_cb) {
		return -EINVAL;
	}

	/* The callback list and the pending state are only accessed under
	 * the host lock (see pub_key_ready()).
	 */
	bt_dev_lock();

	if (atomic_test_bit(bt_dev.flags, BT_DEV_HAS_PUB_KEY)) {
		/* Kept until bt_pub_key_drop() or bt_pub_key_hci_disrupted():
		 * pairings and OOB data may be using it.
		 */
		bt_dev_unlock();
		return -EALREADY;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&pub_key_cb_slist, cb, node) {
		if (cb == new_cb) {
			bt_dev_unlock();
			LOG_DBG("Callback already registered");
			return -EALREADY;
		}
	}

	sys_slist_prepend(&pub_key_cb_slist, &new_cb->node);

	if (atomic_test_and_set_bit(flags, PENDING_PUB_KEY)) {
		bt_dev_unlock();
		return 0;
	}

	/* A DH Key calculation still pending from before the previous key was
	 * dropped shares the key storage: dh_key_ready() starts the generation
	 * once the calculation has been delivered.
	 */
	start = !atomic_test_bit(flags, PENDING_DHKEY);
	bt_dev_unlock();

	if (start) {
		pub_key_work_submit();
	}

	return 0;
}

void bt_pub_key_drop(void)
{
	/* A calculation that still uses the private key delays the next
	 * generation, see bt_pub_key_gen().
	 */
	bt_dev_lock();
	atomic_clear_bit(bt_dev.flags, BT_DEV_HAS_PUB_KEY);
	bt_dev_unlock();
}

void bt_pub_key_hci_disrupted(void)
{
	struct bt_pub_key_cb *cb, *next;
	sys_slist_t cbs;

	bt_dev_lock();
	pub_key_disruptions++;
	cbs = pub_key_cb_slist;
	sys_slist_init(&pub_key_cb_slist);
	atomic_clear_bit(flags, PENDING_PUB_KEY);
	atomic_clear_bit(flags, PUB_KEY_READY);
	/* Dropped here rather than by the HCI Reset, which a driver may skip:
	 * the next request generates a new key.
	 */
	atomic_clear_bit(bt_dev.flags, BT_DEV_HAS_PUB_KEY);
	bt_dev_unlock();

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&cbs, cb, next, node) {
		if (cb->func) {
			cb->func(NULL);
		}
	}
}

const uint8_t *bt_pub_key_get(void)
{
	if (IS_ENABLED(CONFIG_BT_USE_DEBUG_KEYS)) {
		return debug_public_key;
	}

	if (atomic_test_bit(bt_dev.flags, BT_DEV_HAS_PUB_KEY)) {
		return pub_key;
	}

	return NULL;
}

int bt_dh_key_gen(const uint8_t remote_pk[BT_PUB_KEY_LEN], bt_dh_key_cb_t cb)
{
	/* The pending state, the callback and the reference to the remote key
	 * are only accessed under the host lock, here, in generate_dh_key(),
	 * dh_key_ready() and bt_dh_key_gen_release().
	 */
	bt_dev_lock();

	if (dh_key_cb == cb) {
		bt_dev_unlock();
		return -EALREADY;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_HAS_PUB_KEY)) {
		bt_dev_unlock();
		return -EADDRNOTAVAIL;
	}

	if (dh_key_cb ||
	    atomic_test_bit(flags, PENDING_PUB_KEY) ||
	    atomic_test_and_set_bit(flags, PENDING_DHKEY)) {
		bt_dev_unlock();
		return -EBUSY;
	}

	dh_key_cb = cb;

	ecc.remote_pk_le = remote_pk;

	bt_dev_unlock();

	if (IS_ENABLED(CONFIG_BT_LONG_WQ)) {
		bt_long_wq_submit(&dh_key_work);
	} else {
		k_work_submit(&dh_key_work);
	}

	return 0;
}

void bt_dh_key_gen_release(const uint8_t remote_pk[BT_PUB_KEY_LEN])
{
	bt_dev_lock();

	if (ecc.remote_pk_le == remote_pk) {
		ecc.remote_pk_le = NULL;
	}

	bt_dev_unlock();
}

#ifdef ZTEST_UNITTEST
uint8_t const *bt_ecc_get_public_key(void)
{
	return pub_key;
}

uint8_t const *bt_ecc_get_internal_debug_public_key(void)
{
	return debug_public_key;
}

sys_slist_t *bt_ecc_get_pub_key_cb_slist(void)
{
	return &pub_key_cb_slist;
}

bt_dh_key_cb_t *bt_ecc_get_dh_key_cb(void)
{
	return &dh_key_cb;
}
#endif /* ZTEST_UNITTEST */
