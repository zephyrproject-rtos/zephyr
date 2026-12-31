/** @file
 *  @brief Internal API for Generic Attribute Profile handling.
 */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>

#define BT_GATT_PERM_READ_MASK			(BT_GATT_PERM_READ | \
						BT_GATT_PERM_READ_ENCRYPT | \
						BT_GATT_PERM_READ_AUTHEN | \
						BT_GATT_PERM_READ_LESC)
#define BT_GATT_PERM_WRITE_MASK			(BT_GATT_PERM_WRITE | \
						BT_GATT_PERM_WRITE_ENCRYPT | \
						BT_GATT_PERM_WRITE_AUTHEN | \
						BT_GATT_PERM_WRITE_LESC)
#define BT_GATT_PERM_ENCRYPT_MASK		(BT_GATT_PERM_READ_ENCRYPT | \
						BT_GATT_PERM_WRITE_ENCRYPT)
#define BT_GATT_PERM_AUTHEN_MASK		(BT_GATT_PERM_READ_AUTHEN | \
						BT_GATT_PERM_WRITE_AUTHEN)
#define BT_GATT_PERM_LESC_MASK			(BT_GATT_PERM_READ_LESC | \
						BT_GATT_PERM_WRITE_LESC)
#define BT_GATT_PERM_READ_ENCRYPT_MASK		(BT_GATT_PERM_READ_ENCRYPT | \
						BT_GATT_PERM_READ_AUTHEN | \
						BT_GATT_PERM_READ_LESC)

#define BT_GATT_DB_HASH_SIZE 16U

void bt_gatt_init(void);
void bt_gatt_connected(struct bt_conn *conn);
void bt_gatt_att_max_mtu_changed(struct bt_conn *conn, uint16_t tx, uint16_t rx);
void bt_gatt_execute_write_ended(struct bt_conn *conn,
				 enum bt_gatt_execute_write_outcome outcome, uint8_t att_err);
void bt_gatt_encrypt_change(struct bt_conn *conn);
void bt_gatt_disconnected(struct bt_conn *conn);

/* The host became ready: send what could not be sent before */
void bt_gatt_ready(void);

/* The host is being disabled, and its keys are about to be reset */
void bt_gatt_disable(void);

/* Test hook, called for each Service Changed dispatch with the number of
 * connections that it was queued to
 */
void bt_testing_gatt_sc_dispatch(uint8_t accepted);

/* Return true to hold back the Service Changed work until
 * bt_testing_gatt_sc_release() is called
 */
bool bt_testing_gatt_sc_hold(void);
void bt_testing_gatt_sc_release(void);

bool bt_gatt_change_aware(struct bt_conn *conn, bool req);

/* Deferred method serving remote reads of the attribute, or NULL */
static inline bt_gatt_deferred_attr_read_func_t
bt_gatt_attr_deferred_read(const struct bt_gatt_attr *attr)
{
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	if (attr->deferred != NULL) {
		return attr->deferred->read;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	return NULL;
}

/* Deferred method serving remote writes of the attribute, or NULL */
static inline bt_gatt_deferred_attr_write_func_t
bt_gatt_attr_deferred_write(const struct bt_gatt_attr *attr)
{
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	if (attr->deferred != NULL) {
		return attr->deferred->write;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	return NULL;
}

/* Deferred method serving remote Write Commands of the attribute, or NULL */
static inline bt_gatt_deferred_attr_write_cmd_func_t
bt_gatt_attr_deferred_write_cmd(const struct bt_gatt_attr *attr)
{
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	if (attr->deferred != NULL) {
		return attr->deferred->write_cmd;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	return NULL;
}

/* Deferred method deciding on remote Prepare Write Requests of the attribute,
 * or NULL
 */
static inline bt_gatt_deferred_attr_authorize_prepare_func_t
bt_gatt_attr_deferred_authorize_prepare(const struct bt_gatt_attr *attr)
{
#if defined(CONFIG_BT_GATT_DEFERRED_RSP) && (CONFIG_BT_ATT_PREPARE_COUNT > 0)
	if (attr->deferred != NULL) {
		return attr->deferred->authorize_prepare;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP && CONFIG_BT_ATT_PREPARE_COUNT > 0 */

	return NULL;
}

int bt_gatt_clear(uint8_t id, const bt_addr_le_t *addr);

/* Clear the GATT state of a peer whose LE bond was removed, unless the
 * BR/EDR bond of the same peer still uses it.
 */
void bt_gatt_le_bond_deleted(uint8_t id, const bt_addr_le_t *addr);

#if defined(CONFIG_BT_GATT_CLIENT)
void bt_gatt_notification(struct bt_conn *conn, uint16_t handle,
			  const void *data, uint16_t length);

void bt_gatt_mult_notification(struct bt_conn *conn, const void *data,
			       uint16_t length);
#else
static inline void bt_gatt_notification(struct bt_conn *conn, uint16_t handle,
					const void *data, uint16_t length)
{
}

static inline void bt_gatt_mult_notification(struct bt_conn *conn,
					     const void *data, uint16_t length)
{
}
#endif /* CONFIG_BT_GATT_CLIENT */

struct bt_gatt_attr;

/* Check attribute permission */
uint8_t bt_gatt_check_perm(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			uint16_t mask);

/* Check the permission of a remote write with opcode @p op, which decides the
 * method a deferred attribute needs for it
 */
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
uint8_t bt_gatt_check_write_perm(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				 uint8_t op);
#else
static inline uint8_t bt_gatt_check_write_perm(struct bt_conn *conn,
					       const struct bt_gatt_attr *attr, uint8_t op)
{
	ARG_UNUSED(op);

	return bt_gatt_check_perm(conn, attr, BT_GATT_PERM_WRITE_MASK);
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

bool bt_gatt_attr_read_authorize(struct bt_conn *conn, const struct bt_gatt_attr *attr);
bool bt_gatt_attr_write_authorize(struct bt_conn *conn, const struct bt_gatt_attr *attr);

/**
 * @brief Whether the GATT database hash is currently valid.
 *
 * When @kconfig{CONFIG_BT_GATT_SERVICE_CHANGED} is disabled this always returns false.
 */
bool bt_gatt_is_db_hash_valid(void);
