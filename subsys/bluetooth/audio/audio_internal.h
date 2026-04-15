/* @file
 * @brief Internal APIs for LE Audio
 *
 * Copyright (c) 2022 Codecoup
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/zassert.h>

#define BT_AUDIO_NOTIFY_RETRY_DELAY_US ((CONFIG_BT_AUDIO_NOTIFY_RETRY_DELAY) * 1250U)

/** Checks if the current thread holds @p _mutex and asserts if it does */
#define BT_AUDIO_LOCK_ASSERT(_mutex)                                                               \
	ZASSERT((_mutex)->owner == k_current_get(), "Audio lock %p not held by %p", (_mutex),      \
		k_current_get())

/** Checks if the current thread does not hold @p _mutex and asserts if it does */
#define BT_AUDIO_LOCK_NOT_HELD_ASSERT(_mutex)                                                      \
	ZASSERT((_mutex)->owner != k_current_get(), "Audio lock %p held by %p", (_mutex),          \
		k_current_get())

/** Lock an LE Audio mutex, waiting indefinitely. */
void bt_audio_mutex_lock_forever(struct k_mutex *mutex);

/** Unlock an LE Audio mutex held by the current thread. */
void bt_audio_mutex_unlock(struct k_mutex *mutex);

/** @brief LE Audio Attribute User Data. */
struct bt_audio_attr_user_data {
	/** Attribute read callback */
	ssize_t (*read)(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			void *buf, uint16_t len, uint16_t offset);

	/** Attribute write callback */
	ssize_t	(*write)(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 const void *buf, uint16_t len, uint16_t offset,
			 uint8_t flags);

	/** Attribute user data */
	void *user_data;
};

/** LE Audio Read Characteristic value helper. */
ssize_t bt_audio_read_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			   void *buf, uint16_t len, uint16_t offset);

/** LE Audio Write Characteristic value helper. */
ssize_t bt_audio_write_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			    const void *buf, uint16_t len, uint16_t offset, uint8_t flags);

#define BT_AUDIO_ATTR_USER_DATA_INIT(_read, _write, _user_data) \
{ \
	.read = _read, \
	.write = _write, \
	.user_data = _user_data, \
}

/** Helper to define LE Audio characteristic. */
#define BT_AUDIO_CHRC(_uuid, _props, _perm, _read, _write, _user_data) \
	BT_GATT_CHARACTERISTIC(_uuid, _props, _perm, bt_audio_read_chrc, bt_audio_write_chrc, \
			       ((struct bt_audio_attr_user_data[]) { \
				BT_AUDIO_ATTR_USER_DATA_INIT(_read, _write, _user_data), \
			       }))

#define BT_AUDIO_CHRC_USER_DATA(_attr) \
	(((struct bt_audio_attr_user_data *)(_attr)->user_data)->user_data)

/** LE Audio Write CCCD value helper. */
ssize_t bt_audio_ccc_cfg_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			       uint16_t value);

/** Helper to define LE Audio CCC descriptor. */
#define BT_AUDIO_CCC(_changed)                                                                     \
	BT_GATT_CCC_MANAGED(                                                                       \
		((struct bt_gatt_ccc_managed_user_data[]){BT_GATT_CCC_MANAGED_USER_DATA_INIT(      \
			_changed, bt_audio_ccc_cfg_write, NULL)}),                                 \
		(BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_ENCRYPT))

bool bt_audio_valid_ltv(const uint8_t *data, uint8_t data_len);

/** Checks the security of an ACL connection
 *
 * LE Audio requires a 128-bit key from LE Secure connections or where OOB data was used
 *
 * @param conn The ACL connection pointer
 *
 * @retval BT_ATT_ERR_SUCCESS Success
 * @retval BT_ATT_ERR_UNLIKELY Invalid @p conn (NULL, not connected or not ACL)
 * @retval BT_ATT_ERR_AUTHENTICATION Missing LE Secure Connection or OOB data
 * @retval BT_ATT_ERR_ENCRYPTION_KEY_SIZE Key size is not 128-bit
 */
uint8_t bt_audio_security_check(const struct bt_conn *conn);
