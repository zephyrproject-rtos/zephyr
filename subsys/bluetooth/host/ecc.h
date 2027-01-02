/* ecc.h - ECDH helpers */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/sys/slist.h>

/** Key size used in Bluetooth's ECC domain. */
#define BT_ECC_KEY_SIZE            32
/** Length of a Bluetooth ECC public key coordinate. */
#define BT_PUB_KEY_COORD_LEN       (BT_ECC_KEY_SIZE)
/** Length of a Bluetooth ECC public key. */
#define BT_PUB_KEY_LEN             (2 * (BT_PUB_KEY_COORD_LEN))
/** Length of a Bluetooth ECC private key. */
#define BT_PRIV_KEY_LEN            (BT_ECC_KEY_SIZE)
/** Length of a Bluetooth Diffie-Hellman key. */
#define BT_DH_KEY_LEN              (BT_ECC_KEY_SIZE)

/*  @brief Container for public key callback */
struct bt_pub_key_cb {
	/** @brief Callback type for Public Key generation.
	 *
	 *  Used to notify of the local public key or that the local key is not
	 *  available (either because of a failure to read it or because it is
	 *  being regenerated).
	 *
	 *  Called on the Bluetooth workqueue. bt_pub_key_hci_disrupted() calls
	 *  it in its caller's context instead, and so does bt_pub_key_gen()
	 *  with CONFIG_BT_USE_DEBUG_KEYS.
	 *
	 *  @param key The local public key, or NULL in case of no key.
	 */
	void (*func)(const uint8_t key[BT_PUB_KEY_LEN]);

	/* Internal */
	sys_snode_t node;
};

/*  @brief Check if public key is equal to the debug public key.
 *
 *  Compare the Public key to the Bluetooth specification defined debug public
 *  key.
 *
 *  @param cmp_pub_key The public key to compare.
 *
 *  @return True if the public key is the debug public key.
 */
bool bt_pub_key_is_debug(uint8_t *cmp_pub_key);

/*  @brief Check if public key is valid.
 *
 *  Verify that the public key is valid, e.g. that its coordinates lie on the elliptic curve.
 *
 *  @param key The public key to validate.
 *
 *  @return True if the public key is valid.
 */
bool bt_pub_key_is_valid(const uint8_t key[BT_PUB_KEY_LEN]);

/*  @brief Generate a new Public Key.
 *
 *  Generate a new ECC Public Key, unless there is one: a key is kept until
 *  bt_pub_key_drop() or bt_pub_key_hci_disrupted(), as pairings and OOB data
 *  may be using it, and is read with bt_pub_key_get(). Provided cb must
 *  persists until callback is called. Callee adds the callback structure to a
 *  linked list. Registering multiple callbacks requires multiple calls to
 *  bt_pub_key_gen() and separate callback structures. The linked list is
 *  cleared before the registered callbacks are called, so that they can
 *  request a key again.
 *
 *  @param cb Callback to notify the new key.
 *
 *  @retval 0 Success, @p cb is called with the result.
 *  @retval -EALREADY @p cb is already registered, or there is a key.
 *  @retval -EINVAL @p cb is NULL.
 */
int bt_pub_key_gen(struct bt_pub_key_cb *cb);

/*  @brief Drop the Public Key.
 *
 *  The next bt_pub_key_gen() generates a new key. A generation in progress is
 *  not affected.
 */
void bt_pub_key_drop(void);

/*  @brief Cleanup public key callbacks when HCI is disrupted.
 *
 *  Call the registered callbacks without a key, clear the list and the
 *  pending state, and drop the key.
 */
void bt_pub_key_hci_disrupted(void);

/*  @brief Get the current Public Key.
 *
 *  Get the current ECC Public Key.
 *
 *  @return Current key, or NULL if not available.
 */
const uint8_t *bt_pub_key_get(void);

/*  @typedef bt_dh_key_cb_t
 *  @brief Callback type for DH Key calculation.
 *
 *  Used to notify of the calculated DH Key. Called on the Bluetooth
 *  workqueue.
 *
 *  @param key The DH Key, or NULL in case of failure.
 */
typedef void (*bt_dh_key_cb_t)(const uint8_t key[BT_DH_KEY_LEN]);

/*  @brief Calculate a DH Key from a remote Public Key.
 *
 *  Calculate a DH Key from the remote Public Key.
 *
 *  @param remote_pk Remote Public Key. It is not copied: it has to stay valid and
 *                   unchanged until @p cb has been called or
 *                   bt_dh_key_gen_release() has returned.
 *  @param cb Callback to notify the calculated key.
 *
 *  @return Zero on success or negative error code otherwise
 */
int bt_dh_key_gen(const uint8_t remote_pk[BT_PUB_KEY_LEN], bt_dh_key_cb_t cb);

/*  @brief Stop using the remote Public Key of a DH Key calculation.
 *
 *  After this has returned, the key given to bt_dh_key_gen() may be changed or
 *  freed. The callback is still called: with NULL, unless the calculation had
 *  already taken the key, so a requester that releases the key ignores the
 *  result.
 *
 *  @param remote_pk The key given to bt_dh_key_gen(). Nothing happens if it is
 *                   not the key of a pending calculation.
 */
void bt_dh_key_gen_release(const uint8_t remote_pk[BT_PUB_KEY_LEN]);
