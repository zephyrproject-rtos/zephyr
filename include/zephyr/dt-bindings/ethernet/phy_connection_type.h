/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup ethernet_phy_conn_type
 * @brief Devicetree index values of the Ethernet `phy-connection-type` property.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_ETHERNET_PHY_CONNECTION_TYPE_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_ETHERNET_PHY_CONNECTION_TYPE_H_

/**
 * @defgroup ethernet_phy_conn_type Ethernet PHY connection types
 * @brief Indices of the `phy-connection-type` devicetree property values
 * @ingroup ethernet
 *
 * Each value is the index of one string of the `phy-connection-type` enum of
 * an Ethernet controller node, as returned by DT_ENUM_IDX() and
 * DT_INST_ENUM_IDX(). The values follow the order of the enum in the
 * binding.
 *
 * @code{.c}
 * #if DT_INST_ENUM_IDX(0, phy_connection_type) == ETHERNET_PHY_CONN_TYPE_RMII
 * ...
 * #endif
 * @endcode
 *
 * @{
 */

/** Media Independent Interface */
#define ETHERNET_PHY_CONN_TYPE_MII        0
/** Reduced Media Independent Interface */
#define ETHERNET_PHY_CONN_TYPE_RMII       1
/** Gigabit Media Independent Interface */
#define ETHERNET_PHY_CONN_TYPE_GMII       2
/** Reduced Gigabit Media Independent Interface, no clock delay added by the PHY */
#define ETHERNET_PHY_CONN_TYPE_RGMII      3
/** RGMII with the RX and TX clock delays added by the PHY */
#define ETHERNET_PHY_CONN_TYPE_RGMII_ID   4
/** RGMII with the TX clock delay added by the PHY */
#define ETHERNET_PHY_CONN_TYPE_RGMII_TXID 5
/** RGMII with the RX clock delay added by the PHY */
#define ETHERNET_PHY_CONN_TYPE_RGMII_RXID 6
/** Ten-Bit Interface */
#define ETHERNET_PHY_CONN_TYPE_TBI        7
/** Reduced Ten-Bit Interface */
#define ETHERNET_PHY_CONN_TYPE_RTBI       8
/** Serial Media Independent Interface */
#define ETHERNET_PHY_CONN_TYPE_SMII       9
/** Serial Gigabit Media Independent Interface */
#define ETHERNET_PHY_CONN_TYPE_SGMII      10
/** Reverse MII, the MAC presents the PHY side of the interface */
#define ETHERNET_PHY_CONN_TYPE_REV_MII    11
/** 10 Gigabit Media Independent Interface */
#define ETHERNET_PHY_CONN_TYPE_XGMII      12
/** Multimedia over Coax Alliance interface */
#define ETHERNET_PHY_CONN_TYPE_MOCA       13
/** Quad Serial Gigabit Media Independent Interface */
#define ETHERNET_PHY_CONN_TYPE_QSGMII     14
/** Turbo Reduced Gigabit Media Independent Interface */
#define ETHERNET_PHY_CONN_TYPE_TRGMII     15
/** PHY integrated in the MAC, connected over an unspecified internal interface */
#define ETHERNET_PHY_CONN_TYPE_INTERNAL   16

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_ETHERNET_PHY_CONNECTION_TYPE_H_ */
