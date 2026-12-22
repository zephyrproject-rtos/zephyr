/** @file
 *  @brief Bluetooth Personal Area Networking Profile (PAN)
 */

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_BLUETOOTH_CLASSIC_PAN_H_
#define ZEPHYR_INCLUDE_BLUETOOTH_CLASSIC_PAN_H_

#include <stdint.h>

#include <zephyr/bluetooth/conn.h>

#if defined(CONFIG_BT_PAN_NET)
#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Personal Area Networking Profile (PAN)
 * @defgroup bt_pan Personal Area Networking Profile (PAN)
 * @since 4.6
 * @version 0.1.0
 * @ingroup bluetooth
 * @{
 *
 * The PAN User (PANU) and Network Access Point (NAP) roles over BNEP.
 *
 * Limitations:
 *
 * - A device runs one role, chosen once with @ref bt_pan_register.
 * - There is at most one PAN session per ACL connection.
 * - The NAP role terminates each BNEP session in the local network stack. It
 *   does not forward Ethernet frames between BNEP sessions (PAN 1.0 section
 *   5.4), so peers only reach the NAP itself, not each other.
 * - A PAN network interface (@c BT_PAN_NET_DEVICE_DEFINE) carries one PAN
 *   session at a time.
 */

/** PAN profile version */
#define BT_PAN_VERSION 0x0100

/**
 * @name NAP network access types
 * Values of the NetAccessType SDP attribute (PAN 1.0 section 8.1.3)
 * @{
 */
#define BT_PAN_NET_ACCESS_PSTN            0x0000 /**< PSTN */
#define BT_PAN_NET_ACCESS_ISDN            0x0001 /**< ISDN */
#define BT_PAN_NET_ACCESS_DSL             0x0002 /**< DSL */
#define BT_PAN_NET_ACCESS_CABLE_MODEM     0x0003 /**< Cable modem */
#define BT_PAN_NET_ACCESS_ETHERNET_10M    0x0004 /**< 10 Mb Ethernet */
#define BT_PAN_NET_ACCESS_ETHERNET_100M   0x0005 /**< 100 Mb Ethernet */
#define BT_PAN_NET_ACCESS_TOKEN_RING_4M   0x0006 /**< 4 Mb Token Ring */
#define BT_PAN_NET_ACCESS_TOKEN_RING_16M  0x0007 /**< 16 Mb Token Ring */
#define BT_PAN_NET_ACCESS_TOKEN_RING_100M 0x0008 /**< 100 Mb Token Ring */
#define BT_PAN_NET_ACCESS_FDDI            0x0009 /**< FDDI */
#define BT_PAN_NET_ACCESS_GSM             0x000a /**< GSM */
#define BT_PAN_NET_ACCESS_CDMA            0x000b /**< CDMA */
#define BT_PAN_NET_ACCESS_GPRS            0x000c /**< GPRS */
#define BT_PAN_NET_ACCESS_3G              0x000d /**< 3G cellular */
#define BT_PAN_NET_ACCESS_OTHER           0xfffe /**< Other */
/** @} */

/** @brief PAN role */
enum bt_pan_role {
	/** Personal Area Network User */
	BT_PAN_ROLE_PANU = 0,
	/** Network Access Point */
	BT_PAN_ROLE_NAP = 1,
};

/** @brief PAN connection state */
enum bt_pan_state {
	/** BNEP connection is not established */
	BT_PAN_STATE_DISCONNECTED = 0,
	/** BNEP connection is being established */
	BT_PAN_STATE_CONNECTING = 1,
	/** BNEP connection is established */
	BT_PAN_STATE_CONNECTED = 2,
};

/** @brief Network access advertised in the NAP SDP record */
struct bt_pan_nap_info {
	/** Network the NAP gives access to, one of BT_PAN_NET_ACCESS_* */
	uint16_t net_access_type;
	/** Maximum network access data rate (PAN 1.0 section 8.1.3) */
	uint32_t max_net_access_rate;
};

struct bt_pan;

/** @brief PAN callbacks
 *
 *  The callbacks are called from the Bluetooth host RX context. They must
 *  not block, and must not wait for anything that needs that context to
 *  make progress.
 */
struct bt_pan_cb {
	/** Accept an incoming BNEP connection.
	 *
	 *  Optional. Without it a NAP accepts every connection and a PANU
	 *  refuses them.
	 *
	 *  @return 0 to accept, negative errno to reject.
	 */
	int (*accept)(struct bt_conn *conn);

	/** BNEP connection established */
	void (*connected)(struct bt_pan *pan);

	/** BNEP connection terminated.
	 *
	 *  @p pan and its network interface binding stay valid until this
	 *  returns. The session may be reused for a new connection afterwards.
	 */
	void (*disconnected)(struct bt_pan *pan);

	/** Ethernet frame received (without BNEP header).
	 *
	 *  Only called for sessions that are not attached to a network
	 *  interface. The buffer is only valid until this callback returns.
	 *  Call net_buf_ref() to keep it longer and net_buf_unref() when done.
	 */
	void (*recv)(struct bt_pan *pan, struct net_buf *buf);
};

/** @brief Register PAN role and callbacks
 *
 *  Registers the role's SDP record and starts accepting BNEP connections.
 *  This is a one-time operation, to be done after bt_enable() and before
 *  any PAN connection activity.
 *
 *  @param role PAN role (PANU or NAP).
 *  @param cb Callback structure. It must stay valid while Bluetooth is on.
 *  @param nap Network access to advertise. Required for NAP, must be NULL
 *             for PANU.
 *
 *  @retval 0 PAN role and callbacks registered.
 *  @retval -EINVAL @p cb is NULL, @p role is invalid, or @p nap does not
 *          match @p role.
 *  @retval -EALREADY PAN was already registered.
 *  @return Other negative errno if the SDP record or the BNEP L2CAP server
 *          could not be registered. PAN then stays unregistered.
 */
int bt_pan_register(enum bt_pan_role role, const struct bt_pan_cb *cb,
		    const struct bt_pan_nap_info *nap);

/** @brief Get active PAN session for ACL connection
 *
 *  @param conn ACL connection.
 *
 *  @return PAN session or NULL if BNEP is not active.
 */
struct bt_pan *bt_pan_get(struct bt_conn *conn);

/** @brief Look up PAN session slot for ACL connection
 *
 *  @param conn ACL connection.
 *
 *  @return PAN session slot or NULL if @p conn is NULL or its index is invalid.
 */
struct bt_pan *bt_pan_lookup(struct bt_conn *conn);

/** @brief Initiate BNEP connection (PANU role)
 *
 *  @param conn ACL connection to NAP.
 *  @param pan PAN session from @ref bt_pan_lookup for @p conn.
 *
 *  @retval 0 BNEP connection started.
 *  @retval -EINVAL An argument is NULL, the role is not PANU, or @p pan is not
 *          the session of @p conn.
 *  @retval -EALREADY A BNEP channel already exists for @p pan.
 *  @retval -EBUSY The previous session of @p pan is still being torn down.
 *  @retval -ENOMEM L2CAP could not allocate resources for the channel.
 *  @retval -EIO Security setup or L2CAP connection failed.
 */
int bt_pan_connect(struct bt_conn *conn, struct bt_pan *pan);

/** @brief Disconnect BNEP session
 *
 *  @param pan PAN session.
 *
 *  @retval 0 BNEP disconnect initiated.
 *  @retval -EINVAL @p pan is NULL.
 *  @retval -ENOTCONN BNEP session is not connected.
 *  @retval -EALREADY BNEP disconnect is already in progress.
 */
int bt_pan_disconnect(struct bt_pan *pan);

/** @brief Send an Ethernet frame over BNEP
 *
 *  Allocate @p buf with @ref bt_pan_alloc_buf. That reserves a BNEP type byte
 *  and @ref BT_L2CAP_CHAN_SEND_RESERVE bytes of L2CAP headroom, and the buffer
 *  user data is large enough for the host TX completion callback.
 *
 *  Ownership of @p buf moves to the stack only when this function returns 0.
 *  On failure @p buf is unchanged, and the caller still owns it and must
 *  unreference it. A frame accepted for a session is never sent on a later
 *  session of the same @p pan.
 *
 *  May be called from any thread.
 *
 *  @param pan PAN session.
 *  @param buf Ethernet frame from @ref bt_pan_alloc_buf.
 *
 *  @retval 0 Frame was queued.
 *  @retval -EINVAL @p pan or @p buf is NULL, or @p buf has insufficient headroom.
 *  @retval -ENOTCONN BNEP session is not connected, or is disconnecting.
 *  @retval -EMSGSIZE The frame does not fit the peer's L2CAP MTU.
 *  @retval -ESHUTDOWN The L2CAP channel is shutting down.
 *  @return Other negative errno from L2CAP if the frame could not be queued.
 */
int bt_pan_send(struct bt_pan *pan, struct net_buf *buf);

/** @brief Allocate a buffer for an Ethernet frame
 *
 *  The buffer has headroom for the BNEP header and L2CAP send headers, and
 *  user-data space for the host TX callback. Pass it to @ref bt_pan_send.
 *
 *  @param len Ethernet frame length, not including the BNEP header.
 *
 *  @return Allocated buffer, or NULL if no buffer is available or @p len does
 *          not fit.
 */
struct net_buf *bt_pan_alloc_buf(size_t len);

/** @brief Get PAN connection state */
enum bt_pan_state bt_pan_get_state(const struct bt_pan *pan);

/** @brief Get PAN role */
enum bt_pan_role bt_pan_get_role(const struct bt_pan *pan);

/** @brief Get ACL connection for PAN session */
struct bt_conn *bt_pan_get_conn(const struct bt_pan *pan);

#if defined(CONFIG_BT_PAN_NET)

/** @brief PAN network device context */
struct bt_pan_net_context {
	/** MAC address */
	uint8_t mac_addr[6];
	/** Associated PAN session */
	struct bt_pan *pan;
};

/** @cond INTERNAL_HIDDEN */
int bt_pan_net_init(const struct device *dev);

extern const struct ethernet_driver_api bt_pan_net_api;
/** @endcond */

/** @brief Attach a PAN session to a PAN network interface
 *
 *  The interface must be a device created with @ref BT_PAN_NET_DEVICE_DEFINE.
 *  A session and an interface bind one-to-one. The binding is released when
 *  the session disconnects, after the disconnected callback returns, or by
 *  @ref bt_pan_net_detach. Attach, detach and interface TX are serialized, so
 *  a frame queued by the interface goes to the session bound at that time.
 *
 *  May be called from any thread, typically from the connected callback.
 *
 *  @param pan PAN session.
 *  @param iface PAN network interface.
 *
 *  @retval 0 Session is bound to @p iface.
 *  @retval -EINVAL @p pan or @p iface is NULL, or @p iface is not a PAN device.
 *  @retval -ENOTCONN @p pan is not connected.
 *  @retval -EBUSY @p iface or @p pan is already bound to a different peer.
 *  @retval -ENODEV The controller BR/EDR address is not available.
 */
int bt_pan_net_attach(struct bt_pan *pan, struct net_if *iface);

/** @brief Detach a PAN session from its network interface
 *
 *  Does nothing if @p pan is not attached. May be called from any thread.
 *
 *  @param pan PAN session.
 */
void bt_pan_net_detach(struct bt_pan *pan);

/** @brief Get network interface for a PAN network device
 *
 *  @param dev Network device created with BT_PAN_NET_DEVICE_DEFINE.
 *
 *  @return Network interface or NULL if not found.
 */
struct net_if *bt_pan_net_get_iface(const struct device *dev);

/** @brief Define a Bluetooth PAN network device
 *
 *  The interface MTU is the 1500-octet Ethernet MTU.
 *
 *  @param name Device instance name.
 *  @param dev_name Network device name string.
 *  @param ... Six-byte MAC address as individual octet values. It is replaced
 *         with the controller BR/EDR address when a session is attached.
 */
#define BT_PAN_NET_DEVICE_DEFINE(name, dev_name, ...)			\
	static struct bt_pan_net_context name##_ctx = {			\
		.mac_addr = { __VA_ARGS__ },				\
	};								\
	NET_DEVICE_INIT(name, dev_name, bt_pan_net_init, NULL,		\
			&name##_ctx, NULL, CONFIG_ETH_INIT_PRIORITY,	\
			&bt_pan_net_api, ETHERNET_L2,			\
			NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU)

#endif /* CONFIG_BT_PAN_NET */

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_BLUETOOTH_CLASSIC_PAN_H_ */
