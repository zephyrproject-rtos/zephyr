/** @file
 *  @brief Attribute Protocol handling.
 */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_BLUETOOTH_ATT_H_
#define ZEPHYR_INCLUDE_BLUETOOTH_ATT_H_

/**
 * @brief Attribute Protocol (ATT)
 * @defgroup bt_att Attribute Protocol (ATT)
 * @since 1.1
 * @version 1.2.0
 * @ingroup bluetooth
 * @{
 */

#include <stdint.h>
#include <stddef.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Error codes for Error response PDU
 *
 * Defined by The Bluetooth Core Specification, Version 5.4, Vol 3, Part F, Section 3.4.1.1
 */
/** The ATT operation was successful */
#define BT_ATT_ERR_SUCCESS			0x00
/** The attribute handle given was not valid on the server */
#define BT_ATT_ERR_INVALID_HANDLE		0x01
/** The attribute cannot be read */
#define BT_ATT_ERR_READ_NOT_PERMITTED		0x02
/** The attribute cannot be written */
#define BT_ATT_ERR_WRITE_NOT_PERMITTED		0x03
/** The attribute PDU was invalid */
#define BT_ATT_ERR_INVALID_PDU			0x04
/** The attribute requires authentication before it can be read or written */
#define BT_ATT_ERR_AUTHENTICATION		0x05
/** The ATT Server does not support the request received from the client */
#define BT_ATT_ERR_NOT_SUPPORTED		0x06
/** Offset specified was past the end of the attribute */
#define BT_ATT_ERR_INVALID_OFFSET		0x07
/** The attribute requires authorization before it can be read or written */
#define BT_ATT_ERR_AUTHORIZATION		0x08
/** Too many prepare writes have been queued */
#define BT_ATT_ERR_PREPARE_QUEUE_FULL		0x09
/** No attribute found within the given attribute handle range */
#define BT_ATT_ERR_ATTRIBUTE_NOT_FOUND		0x0a
/** The attribute cannot be read using the ATT_READ_BLOB_REQ PDU */
#define BT_ATT_ERR_ATTRIBUTE_NOT_LONG		0x0b
/** The Encryption Key Size used for encrypting this link is too short */
#define BT_ATT_ERR_ENCRYPTION_KEY_SIZE		0x0c
/** The attribute value length is invalid for the operation */
#define BT_ATT_ERR_INVALID_ATTRIBUTE_LEN	0x0d
/**
 * @brief The attribute request that was requested has encountered an error that was unlikely
 *
 * The attribute request could therefore not be completed as requested
 */
#define BT_ATT_ERR_UNLIKELY			0x0e
/** The attribute requires encryption before it can be read or written */
#define BT_ATT_ERR_INSUFFICIENT_ENCRYPTION	0x0f
/**
 * @brief The attribute type is not a supported grouping attribute
 *
 * The attribute type is not a supported grouping attribute as defined by a higher layer
 * specification.
 */
#define BT_ATT_ERR_UNSUPPORTED_GROUP_TYPE	0x10
/** Insufficient Resources to complete the request */
#define BT_ATT_ERR_INSUFFICIENT_RESOURCES	0x11
/** The server requests the client to rediscover the database */
#define BT_ATT_ERR_DB_OUT_OF_SYNC		0x12
/** The attribute parameter value was not allowed */
#define BT_ATT_ERR_VALUE_NOT_ALLOWED		0x13

/* Common Profile Error Codes
 *
 * Defined by the Supplement to the Bluetooth Core Specification (CSS), v11, Part B, Section 1.2.
 */
/** Write Request Rejected */
#define BT_ATT_ERR_WRITE_REQ_REJECTED		0xfc
/** Client Characteristic Configuration Descriptor Improperly Configured */
#define BT_ATT_ERR_CCC_IMPROPER_CONF		0xfd
/** Procedure Already in Progress */
#define BT_ATT_ERR_PROCEDURE_IN_PROGRESS	0xfe
/** Out of Range */
#define BT_ATT_ERR_OUT_OF_RANGE			0xff

/* Version 5.2, Vol 3, Part F, 3.2.9 defines maximum attribute length to 512 */
#define BT_ATT_MAX_ATTRIBUTE_LEN		512

/* Handle 0x0000 is reserved for future use */
#define BT_ATT_FIRST_ATTRIBUTE_HANDLE           0x0001
/* 0xffff is defined as the maximum, and thus last, valid attribute handle */
#define BT_ATT_LAST_ATTRIBUTE_HANDLE            0xffff

/** Converts a ATT error to string.
 *
 * The error codes are described in the Bluetooth Core specification,
 * Vol 3, Part F, Section 3.4.1.1 and in
 * The Supplement to the Bluetooth Core Specification (CSS), v11,
 * Part B, Section 1.2.
 *
 * The ATT and GATT documentation found in Vol 4, Part F and
 * Part G describe when the different error codes are used.
 *
 * See also the defined BT_ATT_ERR_* macros.
 *
 * @return The string representation of the ATT error code.
 *         If @kconfig{CONFIG_BT_ATT_ERR_TO_STR} is not enabled,
 *         this just returns the empty string
 */
#if defined(CONFIG_BT_ATT_ERR_TO_STR)
const char *bt_att_err_to_str(uint8_t att_err);
#else
#include <zephyr/toolchain.h>

static inline const char *bt_att_err_to_str(uint8_t att_err)
{
	ARG_UNUSED(att_err);

	return "";
}
#endif

/** @cond INTERNAL_HIDDEN */
/**
 * @brief Test function to disconnect a single EATT bearer
 *
 * @kconfig_dep{CONFIG_BT_EATT,CONFIG_BT_TESTING}
 *
 * @param conn The connection to disconnect the EATT bearer on
 * @return 0 in case of success, else negative errno value
 */
int bt_eatt_disconnect_one(struct bt_conn *conn);

/**
 * @brief Test function to reconfigure all EATT channels on connection
 *
 * @kconfig_dep{CONFIG_BT_EATT,CONFIG_BT_TESTING}
 *
 * @param conn The connection to disconnect the EATT bearer on
 * @return 0 in case of success, else negative errno value
 */
int bt_eatt_reconfigure(struct bt_conn *conn, uint16_t mtu);
/** @endcond */

/** @brief Connect Enhanced ATT channels
 *
 * Sends a series of Credit Based Connection Requests to connect @p num_channels
 * Enhanced ATT channels. The peer may have limited resources and fewer channels
 * may be created.
 *
 * Fewer channels are also requested when fewer can be allocated: a connection
 * has at most @kconfig{CONFIG_BT_EATT_MAX} channels, counting those connected by
 * either device and those still being connected. @ref bt_eatt_count gives the
 * number of connected channels.
 *
 * Each request carries at most @ref BT_L2CAP_ECRED_CHAN_MAX_PER_REQ channels.
 * If a request cannot be sent, the requests sent before it stay pending and
 * their channels may still be connected.
 *
 * @kconfig_dep{CONFIG_BT_EATT}
 *
 * @param conn The connection to send the request on
 * @param num_channels The number of Enhanced ATT bearers to request.
 * Must be in the range 1 - @kconfig{CONFIG_BT_EATT_MAX}, inclusive.
 *
 * @return 0 in case of success or negative value in case of error.
 * @retval 0 Requests were sent for 1 to @p num_channels channels.
 * @retval -EINVAL @p num_channels is not in the allowed range, or @p conn is NULL
 *         or not an LE connection.
 * @retval -EPERM The security level of @p conn is below @ref BT_SECURITY_L2.
 * @retval -ENOMEM No channel could be allocated, or no resources to send a request.
 * @retval -ENOTCONN @p conn is not connected.
 */
int bt_eatt_connect(struct bt_conn *conn, size_t num_channels);

/** @brief Get number of EATT channels connected.
 *
 * @kconfig_dep{CONFIG_BT_EATT}
 *
 * @param conn The connection to get the number of EATT channels for.
 *
 * @return The number of EATT channels connected.
 * Returns 0 if @p conn is NULL or not connected.
 */
size_t bt_eatt_count(struct bt_conn *conn);

/** @brief ATT bearer over BR/EDR callbacks
 *
 * The callbacks are called on the Bluetooth workqueue. A bearer that failed
 * or disconnected may only be released after the callback returns, so
 * @ref bt_att_br_connect called from the callback for the same connection can
 * return -EALREADY. Connect again from another context, such as a work item.
 */
struct bt_att_br_cb {
	/** @brief The ATT bearer over BR/EDR has connected, or failed to
	 *
	 * Called when a bearer connects, whichever device connected it. GATT
	 * procedures can then be used on @p conn. For a bearer requested with
	 * @ref bt_att_br_connect, also called when it does not connect.
	 *
	 * @param conn BR/EDR ACL connection.
	 * @param err 0 if the bearer is connected, otherwise a negative error
	 *            code for a bearer that @ref bt_att_br_connect requested:
	 *            - -ENOTCONN The ACL connection was lost before the
	 *              bearer connected.
	 *            - -ECONNREFUSED The channel was closed before it was
	 *              connected: the peer refused it or did not answer, the
	 *              connection could not be secured, or
	 *              @ref bt_att_br_disconnect closed it.
	 *            - Other negative error codes from the L2CAP channel
	 *              connection.
	 */
	void (*connected)(struct bt_conn *conn, int err);

	/** @brief The ATT bearer over BR/EDR has disconnected
	 *
	 * Called for a bearer that @ref bt_att_br_cb.connected reported as
	 * connected, also when the ACL connection is lost. After an ATT
	 * transaction timeout or a protocol error the bearer is disconnected
	 * while the ACL connection stays.
	 *
	 * @param conn BR/EDR ACL connection.
	 */
	void (*disconnected)(struct bt_conn *conn);

	/** @internal Internally used field for list handling */
	sys_snode_t _node;
};

/** @brief Register ATT bearer over BR/EDR callbacks
 *
 * @kconfig_dep{CONFIG_BT_ATT_BR}
 *
 * @param cb Callback struct. Must point to memory that remains valid.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p cb is NULL.
 * @retval -EEXIST @p cb was already registered.
 */
int bt_att_br_cb_register(struct bt_att_br_cb *cb);

/** @brief Connect the ATT bearer over BR/EDR
 *
 * Creates the Unenhanced ATT bearer by connecting an L2CAP channel to the
 * ATT PSM (0x001F) of the peer. The result is reported with
 * @ref bt_att_br_cb.connected. The ATT_MTU is negotiated by L2CAP
 * configuration, so the Exchange MTU procedure is not used.
 *
 * The connection is encrypted before the channel is connected, as required by
 * Core v6.2 Vol 3 Part G 5.1.2.
 *
 * @kconfig_dep{CONFIG_BT_ATT_BR}
 *
 * @param conn BR/EDR ACL connection.
 *
 * @retval 0 Connection procedure started.
 * @retval -EINVAL @p conn is NULL or not a BR/EDR connection.
 * @retval -ENOTCONN @p conn is not connected.
 * @retval -EALREADY An ATT bearer exists or is being connected on @p conn.
 * @retval -ENOMEM No ATT context or channel available.
 */
int bt_att_br_connect(struct bt_conn *conn);

/** @brief Disconnect the ATT bearer over BR/EDR
 *
 * Disconnects the L2CAP channel of the ATT bearer. The ACL connection is not
 * affected.
 *
 * @kconfig_dep{CONFIG_BT_ATT_BR}
 *
 * @param conn BR/EDR ACL connection.
 *
 * @retval 0 Disconnection procedure started.
 * @retval -EINVAL @p conn is NULL or not a BR/EDR connection.
 * @retval -ENOTCONN No ATT bearer on @p conn.
 * @retval -EBUSY The bearer requested with @ref bt_att_br_connect has not
 *         started to connect yet. Wait for @ref bt_att_br_cb.connected.
 * @retval -EALREADY The ATT bearer is already being disconnected.
 */
int bt_att_br_disconnect(struct bt_conn *conn);

/** @brief GATT service published in SDP for the ATT bearer over BR/EDR
 *
 * Defined with @ref BT_ATT_BR_SDP_SERVICE.
 */
struct bt_att_br_sdp_service {
	/** UUID of the primary service */
	const struct bt_uuid *uuid;
};

/** @brief Publish the SDP record of a GATT service for BR/EDR
 *
 * With @kconfig{CONFIG_BT_ATT_BR}, an SDP record is published for each
 * registered primary service with UUID @p _uuid, so that the service can be
 * discovered with SDP on BR/EDR (Core v6.2 Vol 3 Part G 9). The records of the
 * GAP and GATT services are always published. This is intended for services
 * whose specification defines SDP interoperability; other services do not
 * have SDP records.
 *
 * Without @kconfig{CONFIG_BT_ATT_BR}, the macro defines nothing.
 *
 * @param _name Name of the definition.
 * @param _uuid Service UUID, a pointer to a @ref bt_uuid.
 */
#define BT_ATT_BR_SDP_SERVICE(_name, _uuid)                                                        \
	COND_CODE_1(CONFIG_BT_ATT_BR,                                                              \
		    (static const STRUCT_SECTION_ITERABLE(bt_att_br_sdp_service,                   \
			_CONCAT(bt_att_br_sdp_service_, _name)) = {.uuid = (_uuid)}),              \
		    (extern const struct bt_att_br_sdp_service                                     \
			_CONCAT(bt_att_br_sdp_service_, _name)))

/** @brief ATT channel option bit field values.
 * @note @ref BT_ATT_CHAN_OPT_UNENHANCED_ONLY and @ref BT_ATT_CHAN_OPT_ENHANCED_ONLY are mutually
 * exclusive and both bits may not be set.
 */
enum bt_att_chan_opt {
	/** Both Enhanced and Unenhanced channels can be used  */
	BT_ATT_CHAN_OPT_NONE = 0x0,
	/** Only Unenhanced channels will be used  */
	BT_ATT_CHAN_OPT_UNENHANCED_ONLY = BIT(0),
	/** Only Enhanced channels will be used  */
	BT_ATT_CHAN_OPT_ENHANCED_ONLY = BIT(1),
};

/**
 * @brief Get the maximum notification value size for a connection
 *
 * The value of an ATT_HANDLE_VALUE_NTF PDU is limited to ATT_MTU - 3, where the 3 octets are
 * the opcode and the attribute handle, as defined by the Bluetooth Core Specification,
 * Version 6.1, Vol 3, Part F, Section 3.4.7.1.
 *
 * Values larger than this either have to be truncated by the sender, or read by the client
 * with a read request.
 *
 * @note The ATT_MTU may change during the lifetime of a connection, so the result of this
 * function shall not be cached.
 *
 * @param conn The LE ACL connection to get the maximum notification value size for.
 * @param chan_opt Bearer to get the maximum notification value size for.
 *                 Shall be either @ref BT_ATT_CHAN_OPT_NONE, @ref BT_ATT_CHAN_OPT_UNENHANCED_ONLY
 *                 or @ref BT_ATT_CHAN_OPT_ENHANCED_ONLY (only if @kconfig{CONFIG_BT_EATT} is
 *                 enabled)
 *                 @ref BT_ATT_CHAN_OPT_NONE will get the value for any bearer.
 *
 * @return The maximum notification value size in octets on success.
 * @retval -EINVAL @p conn is NULL, not an ACL connection, or @p chan_opt is invalid.
 * @retval -ENOTCONN @p conn is not connected.
 */
int bt_att_get_max_notify_size(struct bt_conn *conn, enum bt_att_chan_opt chan_opt);

/**
 * @brief Get the maximum indication value size for a connection
 *
 * The value of an ATT_HANDLE_VALUE_IND PDU is limited to ATT_MTU - 3, where the 3 octets are
 * the opcode and the attribute handle, as defined by the Bluetooth Core Specification,
 * Version 6.1, Vol 3, Part F, Section 3.4.7.2. This is the same limit as for notifications.
 *
 * Values larger than this either have to be truncated by the sender, or read by the client
 * with a read request.
 *
 * @note The ATT_MTU may change during the lifetime of a connection, so the result of this
 * function shall not be cached.
 *
 * @param conn The LE ACL connection to get the maximum indication value size for.
 * @param chan_opt Bearer to get the maximum indication value size for.
 *                 Shall be either @ref BT_ATT_CHAN_OPT_NONE, @ref BT_ATT_CHAN_OPT_UNENHANCED_ONLY
 *                 or @ref BT_ATT_CHAN_OPT_ENHANCED_ONLY (only if @kconfig{CONFIG_BT_EATT} is
 *                 enabled)
 *                 @ref BT_ATT_CHAN_OPT_NONE will get the value for any bearer.
 *
 * @return The maximum indication value size in octets on success.
 * @retval -EINVAL @p conn is NULL, not an ACL connection, or @p chan_opt is invalid.
 * @retval -ENOTCONN @p conn is not connected.
 */
static inline int bt_att_get_max_indicate_size(struct bt_conn *conn, enum bt_att_chan_opt chan_opt)
{
	return bt_att_get_max_notify_size(conn, chan_opt);
}

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_BLUETOOTH_ATT_H_ */
