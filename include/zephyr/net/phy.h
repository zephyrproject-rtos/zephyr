/**
 * @file
 *
 * @brief Public APIs for Ethernet PHY drivers.
 */

/*
 * Copyright (c) 2021 IP-Logix Inc.
 * Copyright 2022 NXP
 * Copyright (c) 2025 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_NET_PHY_H_
#define ZEPHYR_INCLUDE_NET_PHY_H_

/**
 * @brief Ethernet PHY Interface
 * @defgroup ethernet_phy Ethernet PHY Interface
 * @since 2.7
 * @version 0.8.0
 * @ingroup networking
 * @{
 */
#include <zephyr/types.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/ethernet/phy_connection_type.h>
#include <zephyr/sys/util_macro.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Ethernet link speeds. */
enum phy_link_speed {
	/** 10Base Half-Duplex */
	LINK_HALF_10BASE = BIT(0),
	/** 10Base Full-Duplex */
	LINK_FULL_10BASE = BIT(1),
	/** 100Base Half-Duplex */
	LINK_HALF_100BASE = BIT(2),
	/** 100Base Full-Duplex */
	LINK_FULL_100BASE = BIT(3),
	/** 1000Base Half-Duplex */
	LINK_HALF_1000BASE = BIT(4),
	/** 1000Base Full-Duplex */
	LINK_FULL_1000BASE = BIT(5),
	/** 2.5GBase Full-Duplex */
	LINK_FULL_2500BASE = BIT(6),
	/** 5GBase Full-Duplex */
	LINK_FULL_5000BASE = BIT(7),
	/** 10GBase Full-Duplex */
	LINK_FULL_10000BASE = BIT(8),
	/** 25GBase Full-Duplex */
	LINK_FULL_25000BASE = BIT(9),
	/** 40GBase Full-Duplex */
	LINK_FULL_40000BASE = BIT(10),
	/** 50GBase Full-Duplex */
	LINK_FULL_50000BASE = BIT(11),
	/** 100GBase Full-Duplex */
	LINK_FULL_100000BASE = BIT(12),
	/** 200GBase Full-Duplex */
	LINK_FULL_200000BASE = BIT(13),
	/** 400GBase Full-Duplex */
	LINK_FULL_400000BASE = BIT(14),
};

/**
 * @brief Check if phy link is full duplex.
 *
 * @param x Link capabilities
 *
 * @return True if link is full duplex, false if not.
 */
#define PHY_LINK_IS_FULL_DUPLEX(x)                                                                 \
	(x & (LINK_FULL_10BASE | LINK_FULL_100BASE | LINK_FULL_1000BASE | LINK_FULL_2500BASE |     \
	      LINK_FULL_5000BASE | LINK_FULL_10000BASE | LINK_FULL_25000BASE |                     \
	      LINK_FULL_40000BASE | LINK_FULL_50000BASE | LINK_FULL_100000BASE |                   \
	      LINK_FULL_200000BASE | LINK_FULL_400000BASE))

/**
 * @brief Check if phy link speed is 1 Gbit/sec.
 *
 * @param x Link capabilities
 *
 * @return True if link is 1 Gbit/sec, false if not.
 */
#define PHY_LINK_IS_SPEED_1000M(x) (x & (LINK_HALF_1000BASE | LINK_FULL_1000BASE))

/**
 * @brief Check if phy link speed is 100 Mbit/sec.
 *
 * @param x Link capabilities
 *
 * @return True if link is 100 Mbit/sec, false if not.
 */
#define PHY_LINK_IS_SPEED_100M(x) (x & (LINK_HALF_100BASE | LINK_FULL_100BASE))

/**
 * @brief Check if phy link speed is 10 Mbit/sec.
 *
 * @param x Link capabilities
 *
 * @return True if link is 10 Mbit/sec, false if not.
 */
#define PHY_LINK_IS_SPEED_10M(x) (x & (LINK_HALF_10BASE | LINK_FULL_10BASE))

/** @brief Link state */
struct phy_link_state {
	/** Link speed */
	enum phy_link_speed speed;
	/** When true the link is active and connected */
	bool is_up;
};

/**
 * @brief Connection type between the MAC and the PHY is not known.
 *
 * Can be used in addition to the ETHERNET_PHY_CONN_TYPE_* values. A PHY driver
 * then keeps the configuration the PHY has from its strapping or from the
 * bootloader.
 */
#define PHY_CONN_TYPE_UNKNOWN 0xFF

/** @cond INTERNAL_HIDDEN */
#define Z_ETH_PHY_DT_CONN_TYPE_MATCH(node_id, phy_node_id)                                         \
	COND_CODE_1(DT_SAME_NODE(DT_PHANDLE(node_id, phy_handle), phy_node_id),                    \
		    (COND_CODE_1(DT_NODE_HAS_PROP(node_id, phy_connection_type),                   \
				 (DT_ENUM_IDX(node_id, phy_connection_type),), ())), ())

#define Z_ETH_PHY_DT_CONN_TYPE(node_id, phy_node_id)                                               \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, phy_handle),                                         \
		    (Z_ETH_PHY_DT_CONN_TYPE_MATCH(node_id, phy_node_id)), ())

#define Z_ETH_PHY_DT_CONN_TYPE_FIRST(...) GET_ARG_N(1, __VA_ARGS__)
/** @endcond */

/**
 * @brief Get the connection type between a PHY and its MAC from the devicetree.
 *
 * This looks for an enabled node that refers to the PHY node with its
 * `phy-handle` property, which is the MAC or the switch port the PHY is
 * connected to, and gives the `phy-connection-type` of that node. PHY drivers
 * use it as the connection type they configure in their init function.
 *
 * @param node_id       Node identifier of the PHY
 * @param default_value Value to use if no enabled node refers to the PHY or if
 *                      that node has no `phy-connection-type` property
 *
 * @return One of the ETHERNET_PHY_CONN_TYPE_* values or @p default_value
 */
#define ETH_PHY_DT_CONN_TYPE(node_id, default_value)                                               \
	Z_ETH_PHY_DT_CONN_TYPE_FIRST(                                                              \
		DT_FOREACH_STATUS_OKAY_NODE_VARGS(Z_ETH_PHY_DT_CONN_TYPE, node_id) default_value)

/**
 * @brief Like ETH_PHY_DT_CONN_TYPE() for an instance of a DT_DRV_COMPAT compatible
 *
 * @param inst          Instance number
 * @param default_value Value to use if the connection type is not known
 *
 * @return One of the ETHERNET_PHY_CONN_TYPE_* values or @p default_value
 */
#define ETH_PHY_DT_INST_CONN_TYPE(inst, default_value)                                             \
	ETH_PHY_DT_CONN_TYPE(DT_DRV_INST(inst), default_value)

/**
 * @brief Check if the connection type of an Ethernet controller is RGMII.
 *
 * This can be used in preprocessor conditionals.
 *
 * @param node_id Node identifier of the Ethernet controller
 *
 * @return 1 if the `phy-connection-type` of the node is RGMII, with or without
 *         internal delays, 0 otherwise.
 */
#define ETH_DT_CONN_TYPE_IS_RGMII(node_id)                                                         \
	UTIL_OR(DT_ENUM_HAS_VALUE(node_id, phy_connection_type, rgmii),                            \
		UTIL_OR(DT_ENUM_HAS_VALUE(node_id, phy_connection_type, rgmii_id),                 \
			UTIL_OR(DT_ENUM_HAS_VALUE(node_id, phy_connection_type, rgmii_txid),       \
				DT_ENUM_HAS_VALUE(node_id, phy_connection_type, rgmii_rxid))))

/**
 * @brief Like ETH_DT_CONN_TYPE_IS_RGMII() for an instance of a DT_DRV_COMPAT compatible
 *
 * @param inst Instance number
 *
 * @return 1 if the `phy-connection-type` of the instance is RGMII, with or
 *         without internal delays, 0 otherwise.
 */
#define ETH_DT_INST_CONN_TYPE_IS_RGMII(inst) ETH_DT_CONN_TYPE_IS_RGMII(DT_DRV_INST(inst))

/**
 * @brief Check if a connection type is one of the RGMII types.
 *
 * @param conn_type One of the ETHERNET_PHY_CONN_TYPE_* values
 *
 * @return True for RGMII with or without internal delays, false otherwise.
 */
static inline bool phy_conn_type_is_rgmii(uint8_t conn_type)
{
	return (conn_type == ETHERNET_PHY_CONN_TYPE_RGMII) ||
	       (conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_ID) ||
	       (conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_TXID) ||
	       (conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_RXID);
}

/**
 * @brief Check if a connection type asks for an internal RGMII RX delay.
 *
 * @param conn_type One of the ETHERNET_PHY_CONN_TYPE_* values
 *
 * @return True if the MAC or the PHY has to delay the RX clock, false if not.
 */
static inline bool phy_conn_type_has_rx_delay(uint8_t conn_type)
{
	return (conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_ID) ||
	       (conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_RXID);
}

/**
 * @brief Check if a connection type asks for an internal RGMII TX delay.
 *
 * @param conn_type One of the ETHERNET_PHY_CONN_TYPE_* values
 *
 * @return True if the MAC or the PHY has to delay the TX clock, false if not.
 */
static inline bool phy_conn_type_has_tx_delay(uint8_t conn_type)
{
	return (conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_ID) ||
	       (conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_TXID);
}

/**
 * @brief Remove internal RGMII delays from a connection type.
 *
 * A MAC that adds an RGMII delay itself uses this to get the connection type
 * it has to pass to the PHY with phy_set_conn_type().
 *
 * @param conn_type One of the ETHERNET_PHY_CONN_TYPE_* values
 * @param rx        Remove the RX delay
 * @param tx        Remove the TX delay
 *
 * @return The connection type without the given delays. A connection type that
 *         is not RGMII is returned as it is.
 */
static inline uint8_t phy_conn_type_remove_delay(uint8_t conn_type, bool rx, bool tx)
{
	bool rx_delay = phy_conn_type_has_rx_delay(conn_type) && !rx;
	bool tx_delay = phy_conn_type_has_tx_delay(conn_type) && !tx;

	if (!phy_conn_type_is_rgmii(conn_type)) {
		return conn_type;
	}

	if (rx_delay && tx_delay) {
		return ETHERNET_PHY_CONN_TYPE_RGMII_ID;
	}

	if (rx_delay) {
		return ETHERNET_PHY_CONN_TYPE_RGMII_RXID;
	}

	if (tx_delay) {
		return ETHERNET_PHY_CONN_TYPE_RGMII_TXID;
	}

	return ETHERNET_PHY_CONN_TYPE_RGMII;
}

/** @brief Ethernet configure link flags. */
enum phy_cfg_link_flag {
	/** Auto-negotiation disable */
	PHY_FLAG_AUTO_NEGOTIATION_DISABLED = BIT(0),
};

/** @brief PLCA (Physical Layer Collision Avoidance) Reconciliation Sublayer configurations */
struct phy_plca_cfg {
	/** PLCA register map version */
	uint8_t version;
	/** PLCA configured mode (enable/disable) */
	bool enable;
	/** PLCA local node identifier */
	uint8_t node_id;
	/** PLCA node count */
	uint8_t node_count;
	/** Additional frames a node is allowed to send in single transmit opportunity (TO) */
	uint8_t burst_count;
	/** Wait time for the MAC to send a new frame before interrupting the burst */
	uint8_t burst_timer;
	/** PLCA to_timer in bit-times, which determines the PLCA transmit opportunity */
	uint8_t to_timer;
};

/**
 * @typedef phy_callback_t
 * @brief Define the callback function signature for
 * `phy_link_callback_set()` function.
 *
 * @param dev       PHY device structure
 * @param state     Pointer to link_state structure.
 * @param user_data Pointer to data specified by user
 */
typedef void (*phy_callback_t)(const struct device *dev, struct phy_link_state *state,
			       void *user_data);

/**
 * @def_driverbackendgroup{Ethernet PHY,ethernet_phy}
 * @ingroup ethernet_phy
 * @{
 */

/**
 * @driver_ops{Ethernet PHY}
 */
__subsystem struct ethphy_driver_api {
	/** @driver_ops_optional @copybrief phy_get_link_state */
	int (*get_link)(const struct device *dev, struct phy_link_state *state);

	/** @driver_ops_optional @copybrief phy_configure_link */
	int (*cfg_link)(const struct device *dev, enum phy_link_speed adv_speeds,
			enum phy_cfg_link_flag flags);

	/**
	 * @driver_ops_optional @copybrief phy_link_callback_set
	 * @important Drivers must invoke the callback once after setting it, even if link state has
	 * not changed.
	 */
	int (*link_cb_set)(const struct device *dev, phy_callback_t cb, void *user_data);

	/** @driver_ops_optional @copybrief phy_read */
	int (*read)(const struct device *dev, uint16_t reg_addr, uint32_t *data);

	/** @driver_ops_optional @copybrief phy_write */
	int (*write)(const struct device *dev, uint16_t reg_addr, uint32_t data);

	/** @driver_ops_optional @copybrief phy_read_c45 */
	int (*read_c45)(const struct device *dev, uint8_t devad, uint16_t regad, uint16_t *data);

	/** @driver_ops_optional @copybrief phy_write_c45 */
	int (*write_c45)(const struct device *dev, uint8_t devad, uint16_t regad, uint16_t data);

#if defined(CONFIG_ETH_PHY_API_CONN_TYPE) || defined(__DOXYGEN__)
	/**
	 * @driver_ops_optional @copybrief phy_set_conn_type
	 * @kconfig_dep{CONFIG_ETH_PHY_API_CONN_TYPE}
	 */
	int (*set_conn_type)(const struct device *dev, uint8_t conn_type);
#endif /* CONFIG_ETH_PHY_API_CONN_TYPE */

#if defined(CONFIG_ETH_PHY_API_PLCA) || defined(__DOXYGEN__)
	/**
	 * @driver_ops_optional @copybrief phy_set_plca_cfg
	 * @kconfig_dep{CONFIG_ETH_PHY_API_PLCA}
	 */
	int (*set_plca_cfg)(const struct device *dev, struct phy_plca_cfg *plca_cfg);

	/**
	 * @driver_ops_optional @copybrief phy_get_plca_cfg
	 * @kconfig_dep{CONFIG_ETH_PHY_API_PLCA}
	 */
	int (*get_plca_cfg)(const struct device *dev, struct phy_plca_cfg *plca_cfg);

	/**
	 * @driver_ops_optional @copybrief phy_get_plca_sts
	 * @kconfig_dep{CONFIG_ETH_PHY_API_PLCA}
	 */
	int (*get_plca_sts)(const struct device *dev, bool *plca_sts);
#endif /* CONFIG_ETH_PHY_API_PLCA */
};

/** @} */

/**
 * @brief      Configure PHY link
 *
 * This route configures the advertised link speeds.
 *
 * @param[in]  dev     PHY device structure
 * @param      speeds  OR'd link speeds to be advertised by the PHY
 * @param      flags   OR'd flags to control the link configuration or 0.
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 * @retval -ENOTSUP If not supported.
 * @retval -EALREADY If already configured with the same speeds and flags.
 */
static inline int phy_configure_link(const struct device *dev, enum phy_link_speed speeds,
				     enum phy_cfg_link_flag flags)
{
	if (DEVICE_API_GET(ethphy, dev)->cfg_link == NULL) {
		return -ENOSYS;
	}

	/* Check if only one speed is set, when auto-negotiation is disabled */
	if ((flags & PHY_FLAG_AUTO_NEGOTIATION_DISABLED) && !IS_POWER_OF_TWO(speeds)) {
		return -EINVAL;
	}

	return DEVICE_API_GET(ethphy, dev)->cfg_link(dev, speeds, flags);
}

/**
 * @brief      Get PHY link state
 *
 * Returns the current state of the PHY link. This can be used by
 * to determine when a link is up and the negotiated link speed.
 *
 *
 * @param[in]  dev    PHY device structure
 * @param      state  Pointer to receive PHY state
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 */
static inline int phy_get_link_state(const struct device *dev, struct phy_link_state *state)
{
	if (DEVICE_API_GET(ethphy, dev)->get_link == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->get_link(dev, state);
}

/**
 * @brief      Set link state change callback
 *
 * Sets a callback that is invoked when link state changes. This is the
 * preferred method for ethernet drivers to be notified of the PHY link
 * state change. The callback will be invoked once after setting it,
 * even if link state has not changed. There can only one callback
 * function set and active at a time. This function is mainly used
 * by ethernet drivers to register a callback to be notified of
 * link state changes and should therefore not be used by applications.
 *
 * @param[in]  dev        PHY device structure
 * @param      callback   Callback handler
 * @param      user_data  Pointer to data specified by user.
 *
 * @retval 0 If successful.
 * @retval -ENOTSUP If not supported.
 */
static inline int phy_link_callback_set(const struct device *dev, phy_callback_t callback,
					void *user_data)
{
	if (DEVICE_API_GET(ethphy, dev)->link_cb_set == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->link_cb_set(dev, callback, user_data);
}

/**
 * @brief      Set the connection type between the MAC and the PHY
 *
 * A PHY driver takes the connection type from the devicetree, see
 * ETH_PHY_DT_CONN_TYPE(), and configures it in its init function. With an
 * RGMII connection type it then adds the internal delays that the connection
 * type asks for. An Ethernet driver only has to call this function if the PHY
 * has to use another connection type than the one in the devicetree, which is
 * the case if the MAC adds an RGMII delay itself. The MAC then passes the
 * connection type without that delay, see phy_conn_type_remove_delay().
 *
 * The PHY device is initialized after the Ethernet device. An Ethernet driver
 * must therefore call this function only from the init function of its
 * network interface and not from its device init function.
 *
 * @kconfig_dep{CONFIG_ETH_PHY_API_CONN_TYPE}
 *
 * @param[in]  dev        PHY device structure
 * @param[in]  conn_type  One of the ETHERNET_PHY_CONN_TYPE_* values or
 *                        PHY_CONN_TYPE_UNKNOWN
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 * @retval -ENOTSUP If the PHY does not support the connection type.
 * @retval -ENOSYS If not implemented by the PHY driver.
 */
static inline int phy_set_conn_type(__maybe_unused const struct device *dev,
				    __maybe_unused uint8_t conn_type)
{
#if defined(CONFIG_ETH_PHY_API_CONN_TYPE)
	if (DEVICE_API_GET(ethphy, dev)->set_conn_type == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->set_conn_type(dev, conn_type);
#else
	return -ENOSYS;
#endif /* CONFIG_ETH_PHY_API_CONN_TYPE */
}

/**
 * @brief      Read PHY registers
 *
 * This routine provides a generic interface to read from a PHY register.
 *
 * @param[in]  dev       PHY device structure
 * @param[in]  reg_addr  Register address
 * @param      value     Pointer to receive read value
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 */
static inline int phy_read(const struct device *dev, uint16_t reg_addr, uint32_t *value)
{
	if (DEVICE_API_GET(ethphy, dev)->read == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->read(dev, reg_addr, value);
}

/**
 * @brief      Write PHY register
 *
 * This routine provides a generic interface to write to a PHY register.
 *
 * @param[in]  dev       PHY device structure
 * @param[in]  reg_addr  Register address
 * @param[in]  value     Value to write
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 */
static inline int phy_write(const struct device *dev, uint16_t reg_addr, uint32_t value)
{
	if (DEVICE_API_GET(ethphy, dev)->write == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->write(dev, reg_addr, value);
}

/**
 * @brief      Read PHY C45 register
 *
 * This routine provides a generic interface to read to a PHY C45 register.
 *
 * @param[in]  dev       PHY device structure
 * @param[in]  devad       Device address
 * @param[in]  regad       Register address
 * @param      data        Pointer to receive read data
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 */
static inline int phy_read_c45(const struct device *dev, uint8_t devad, uint16_t regad,
			       uint16_t *data)
{
	if (DEVICE_API_GET(ethphy, dev)->read_c45 == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->read_c45(dev, devad, regad, data);
}

/**
 * @brief      Write PHY C45 register
 *
 * This routine provides a generic interface to write to a PHY C45 register.
 *
 * @param[in]  dev       PHY device structure
 * @param[in]  devad       Device address
 * @param[in]  regad       Register address
 * @param[in]  data        Data to write
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 */
static inline int phy_write_c45(const struct device *dev, uint8_t devad, uint16_t regad,
				uint16_t data)
{
	if (DEVICE_API_GET(ethphy, dev)->write_c45 == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->write_c45(dev, devad, regad, data);
}

/**
 * @brief      Write PHY PLCA configuration
 *
 * This routine provides a generic interface to configure PHY PLCA settings.
 *
 * @kconfig_dep{CONFIG_ETH_PHY_API_PLCA}
 *
 * @param[in]  dev       PHY device structure
 * @param[in]  plca_cfg  Pointer to plca configuration structure
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 */
static inline int phy_set_plca_cfg(__maybe_unused const struct device *dev,
				   __maybe_unused struct phy_plca_cfg *plca_cfg)
{
#if defined(CONFIG_ETH_PHY_API_PLCA)
	if (DEVICE_API_GET(ethphy, dev)->set_plca_cfg == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->set_plca_cfg(dev, plca_cfg);
#else
	return -ENOSYS;
#endif /* CONFIG_ETH_PHY_API_PLCA */
}

/**
 * @brief      Read PHY PLCA configuration
 *
 * This routine provides a generic interface to get PHY PLCA settings.
 *
 * @kconfig_dep{CONFIG_ETH_PHY_API_PLCA}
 *
 * @param[in]  dev       PHY device structure
 * @param      plca_cfg  Pointer to plca configuration structure
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 */
static inline int phy_get_plca_cfg(__maybe_unused const struct device *dev,
				   __maybe_unused struct phy_plca_cfg *plca_cfg)
{
#if defined(CONFIG_ETH_PHY_API_PLCA)
	if (DEVICE_API_GET(ethphy, dev)->get_plca_cfg == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->get_plca_cfg(dev, plca_cfg);
#else
	return -ENOSYS;
#endif /* CONFIG_ETH_PHY_API_PLCA */
}

/**
 * @brief      Read PHY PLCA status
 *
 * This routine provides a generic interface to get PHY PLCA status.
 *
 * @kconfig_dep{CONFIG_ETH_PHY_API_PLCA}
 *
 * @param[in]  dev          PHY device structure
 * @param      plca_status  Pointer to plca status
 *
 * @retval 0 If successful.
 * @retval -EIO If communication with PHY failed.
 */
static inline int phy_get_plca_sts(__maybe_unused const struct device *dev,
				   __maybe_unused bool *plca_status)
{
#if defined(CONFIG_ETH_PHY_API_PLCA)
	if (DEVICE_API_GET(ethphy, dev)->get_plca_sts == NULL) {
		return -ENOSYS;
	}

	return DEVICE_API_GET(ethphy, dev)->get_plca_sts(dev, plca_status);
#else
	return -ENOSYS;
#endif /* CONFIG_ETH_PHY_API_PLCA */
}

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_NET_PHY_H_ */
