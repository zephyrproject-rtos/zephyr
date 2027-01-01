/*
 * Copyright 2025 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 * @brief Distributed Switch Architecture (DSA)
 */

#ifndef ZEPHYR_INCLUDE_NET_DSA_CORE_H_
#define ZEPHYR_INCLUDE_NET_DSA_CORE_H_

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/ethernet/phy_connection_type.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/phy.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/dsa_tag.h>

/**
 * @brief Distributed Switch Architecture (DSA)
 * @defgroup dsa_core Distributed Switch Architecture (DSA)
 * @since 4.2
 * @version 0.8.0
 * @ingroup networking
 * @{
 */

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_DSA_PORT_MAX_COUNT)
#define DSA_PORT_MAX_COUNT CONFIG_DSA_PORT_MAX_COUNT
#else
#define DSA_PORT_MAX_COUNT 0
#endif

/** @endcond */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Macro for DSA port instance initialization.
 *
 * @param port	DSA port node identifier.
 * @param n	DSA instance number.
 * @param cfg	Pointer to dsa_port_config.
 */
#define DSA_PORT_INST_INIT(port, n, cfg)                                                           \
	ETH_NET_DEVICE_DT_DEFINE(port, dsa_port_initialize, NULL, &dsa_switch_context_##n, cfg,    \
				 CONFIG_ETH_INIT_PRIORITY, &dsa_eth_api, NET_ETH_MTU)
/** @cond INTERNAL_HIDDEN */

#define Z_DSA_NODE_IS_PORT(node) DT_NODE_HAS_COMPAT(node, zephyr_dsa_port)

#define Z_DSA_PORT_COUNT(node) + Z_DSA_NODE_IS_PORT(node)

#define Z_DSA_PORT_INIT(node, fn, n) IF_ENABLED(Z_DSA_NODE_IS_PORT(node), (fn(node, n)))

/** @endcond */

/**
 * @brief Macro for DSA switch instance initialization.
 *
 * The ports of the switch are its enabled child nodes with the zephyr,dsa-port compatible.
 * Other child nodes, such as an MDIO bus, are left to their own drivers.
 *
 * @param n	DSA instance number.
 * @param _dapi	Pointer to dsa_api.
 * @param data	Pointer to private data.
 * @param fn	DSA port instance init function.
 */
#define DSA_SWITCH_INST_INIT(n, _dapi, data, fn)                                                   \
	struct dsa_switch_context dsa_switch_context_##n = {                                       \
		.dapi = _dapi,                                                                     \
		.prv_data = data,                                                                  \
		.init_ports = 0,                                                                   \
		.num_ports = 0 DT_INST_FOREACH_CHILD_STATUS_OKAY(n, Z_DSA_PORT_COUNT),             \
	};                                                                                         \
	DT_INST_FOREACH_CHILD_STATUS_OKAY_VARGS(n, Z_DSA_PORT_INIT, fn, n);

/** DSA switch context data */
struct dsa_switch_context {
	/** Pointers to all DSA user network interfaces */
	struct net_if *iface_user[DSA_PORT_MAX_COUNT];

	/** Pointer to DSA conduit network interface */
	struct net_if *iface_conduit;

	/** DSA specific API callbacks */
	const struct dsa_api *dapi;

	/** Tag protocol of the CPU port, NULL without one */
	const struct dsa_tag_ops *tag;

	/** Instance specific data */
	void *prv_data;

	/** Number of ports in the DSA switch */
	uint8_t num_ports;

	/** Number of initialized ports in the DSA switch */
	uint8_t init_ports;

	/** DSA tagger data provided by instance when connecting to tag protocol */
	void *tagger_data;
};

/**
 * Structure to provide DSA switch api callbacks - it is an augmented
 * struct ethernet_driver_api.
 */
struct dsa_api {
	/** Port init */
	int (*port_init)(const struct device *dev);

	/** Port link change */
	void (*port_phylink_change)(const struct device *phy_dev, struct phy_link_state *state,
				    const struct device *dev);

#if defined(CONFIG_NET_L2_PTP_TIMESTAMPING) || defined(__DOXYGEN__)
	/**
	 * Port TX timestamp handling
	 * @kconfig_dep{CONFIG_NET_L2_PTP_TIMESTAMPING}
	 */
	int (*port_txtstamp)(const struct device *dev, struct net_pkt *pkt);
#endif
	/** Switch setup */
	int (*switch_setup)(const struct dsa_switch_context *dsa_switch_ctx);

	/** Get the device capabilities */
	enum ethernet_hw_caps (*get_capabilities)(const struct device *dev);

	/** Set specific hardware configuration */
	int (*set_config)(const struct device *dev,
			  enum ethernet_config_type type,
			  const struct ethernet_config *config);

	/** Get hardware specific configuration */
	int (*get_config)(const struct device *dev,
			  enum ethernet_config_type type,
			  struct ethernet_config *config);

	/** The interface of the port is brought up (optional) */
	int (*port_enable)(const struct device *dev);

	/** The interface of the port is brought down (optional) */
	int (*port_disable)(const struct device *dev);
};

/** PHY connection type of a port that has no ``phy-connection-type`` property */
#define DSA_PHY_CONN_TYPE_NONE UINT8_MAX

/**
 * @brief Get the PHY connection type of a DSA port from the devicetree
 *
 * @param port DSA port node identifier
 *
 * @return The ``ETHERNET_PHY_CONN_TYPE_*`` value of the ``phy-connection-type``
 *         property of the node, @ref DSA_PHY_CONN_TYPE_NONE without the property
 */
#define DSA_PORT_PHY_CONN_TYPE(port)                                                               \
	DT_ENUM_IDX_OR(port, phy_connection_type, DSA_PHY_CONN_TYPE_NONE)

/**
 * Structure of DSA port configuration.
 */
struct dsa_port_config {
	/** Port mac address */
	struct net_eth_mac_config mcfg;
	/** Port index */
	const int port_idx;
	/** PHY device */
	const struct device *phy_dev;
	/**
	 * PHY connection type, an ``ETHERNET_PHY_CONN_TYPE_*`` value or
	 * @ref DSA_PHY_CONN_TYPE_NONE
	 */
	uint8_t phy_conn_type;
	/** Tag protocol of a CPU port, NULL without one */
	const struct dsa_tag_ops *tag;
	/** Ethernet device connected to the port */
	const struct device *ethernet_connection;
#if defined(CONFIG_NET_L2_PTP_TIMESTAMPING) || defined(__DOXYGEN__)
	/**
	 * PTP clock used on the port
	 * @kconfig_dep{CONFIG_NET_L2_PTP_TIMESTAMPING}
	 */
	const struct device *ptp_clock;
#endif
	/** Instance specific config */
	void *prv_config;
};

/** @cond INTERNAL_HIDDEN */

/*
 * DSA port init
 *
 * Returns:
 *  - 0 if ok, < 0 if error
 */
int dsa_port_initialize(const struct device *dev);

/*
 * DSA transmit function
 *
 * param dev: Port device to transmit
 * param pkt: Network packet
 *
 * Returns:
 *  - 0 if ok, < 0 if error
 */
int dsa_xmit(const struct device *dev, struct net_pkt *pkt);

/*
 * DSA receive function
 *
 * param iface: Interface of conduit port
 * param pkt: Network packet
 *
 * Returns:
 *  - Interface to redirect
 */
struct net_if *dsa_recv(struct net_if *iface, struct net_pkt *pkt);

/*
 * DSA ethernet init function to handle flags
 *
 * param iface: Interface of port
 *
 * Returns:
 *  - 0 if ok, < 0 if error
 */
int dsa_eth_init(struct net_if *iface);

/* Ethernet APIs definition for switch ports */
extern const struct ethernet_driver_api dsa_eth_api;

/** @endcond */

/**
 * @brief      Get network interface of a user port
 *
 * @param      iface     Conduit port
 * @param[in]  port_idx  Port index
 *
 * @return     network interface of the user if successful
 * @return     NULL if user port does not exist
 */
struct net_if *dsa_user_get_iface(struct net_if *iface, int port_idx);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */
#endif /* ZEPHYR_INCLUDE_NET_DSA_CORE_H_ */
