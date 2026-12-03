/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the NXP i.MX NETC controller driver APIs.
 * @ingroup ethernet
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_NXP_IMX_NETC_H__
#define ZEPHYR_INCLUDE_DRIVERS_NXP_IMX_NETC_H__

#include <zephyr/net/dsa_core.h>
#include <zephyr/drivers/ptp_clock.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Buffer descriptor alignment */
#define NETC_BD_ALIGN 128

/** NXP switch tag - Tag Protocol Identifier */
#define NETC_SWITCH_ETHER_TYPE 0x3AFD
/** NXP switch tag - forward type tag length */
#define NETC_SWITCH_TAG_FORWARD_LEN 6

/**
 * @brief Get phy mode from dts property.
 *
 * Default RMII for i.MXRT1180 ENETC which hasn't added the property.
 *
 * @param node_id node identifier.
 */
#define NETC_PHY_MODE(node_id)                                                                     \
	(DT_ENUM_HAS_VALUE(node_id, phy_connection_type, mii)                                      \
		 ? kNETC_MiiMode                                                                   \
		 : (DT_ENUM_HAS_VALUE(node_id, phy_connection_type, rmii)                          \
			    ? kNETC_RmiiMode                                                       \
			    : (DT_ENUM_HAS_VALUE(node_id, phy_connection_type, rgmii)              \
				       ? kNETC_RgmiiMode                                           \
				       : (DT_ENUM_HAS_VALUE(node_id, phy_connection_type, gmii)    \
						  ? kNETC_GmiiMode                                 \
						  : kNETC_RmiiMode))))
/**
 * @brief Convert Zephyr PHY speed to NETC speed type.
 *
 * @param x phy_link_speed.
 */
#define PHY_TO_NETC_SPEED(x)                                                                       \
	(PHY_LINK_IS_SPEED_1000M(x)                                                                \
		 ? kNETC_MiiSpeed1000M                                                             \
		 : (PHY_LINK_IS_SPEED_100M(x) ? kNETC_MiiSpeed100M : kNETC_MiiSpeed10M))

/**
 * @brief Convert Zephyr PHY speed to NETC duplex type.
 *
 * @param x phy_link_speed.
 */
#define PHY_TO_NETC_DUPLEX_MODE(x)                                                                 \
	(PHY_LINK_IS_FULL_DUPLEX(x) ? kNETC_MiiFullDuplex : kNETC_MiiHalfDuplex)

#if defined(FSL_FEATURE_NETC_HAS_SWITCH_TAG) && FSL_FEATURE_NETC_HAS_SWITCH_TAG
/** NETC supports NXP switch tag */
#define NETC_SWITCH_TAG_SUPPORT 1
#endif

#if defined(CONFIG_DT_HAS_NXP_IMX_NETC_VSI_ENABLED) && \
	!defined(CONFIG_DT_HAS_NXP_IMX_NETC_PSI_ENABLED)
/** NETC VSI used only, for multi-core case */
#define NETC_VSI_USED_ONLY 1
#endif

#if defined(CONFIG_DSA_NXP_IMX_NETC) && (!defined(NETC_SWITCH_TAG_SUPPORT))
/** NETC switch uses no-tag driver implemented in host driver */
#define NETC_SWITCH_NO_TAG_DRIVER_SUPPORT 1

/*
 * For tag supported switch, tag driver handles timestamping.
 * For no-tag supported switch, export timestamp functions for host driver to handle.
 */
#if defined(CONFIG_PTP_CLOCK_NXP_NETC)

/**
 * @brief Store TX timestamp ID into pkt just sent.
 *
 * The TX timestamping pkt is sent with a TX timestamp ID generated.
 * The pkt will be enqueued with the ID waiting for a response pkt
 * containing timestamp.
 *
 * @param device Ethernet device.
 * @param id TX timestamp ID of the pkt just sent.
 */
void dsa_netc_port_txtsid(const struct device *dev, uint16_t id);

/**
 * @brief Handle TX timestamp pkt.
 *
 * When getting timestamp response pkt, the TX timestamping pkt can be
 * dequeued matching with TX timestamp ID.
 *
 * @param dsa_switch_ctx DSA switch context.
 * @param ts_req_id TX timestamp ID.
 * @param timestamp timestamp.
 */
void dsa_netc_port_twostep_timestamp(struct dsa_switch_context *dsa_switch_ctx, uint16_t ts_req_id,
				     uint32_t timestamp);
#endif /* CONFIG_PTP_CLOCK_NXP_NETC */
#endif /* CONFIG_DSA_NXP_IMX_NETC && !NETC_SWITCH_TAG_SUPPORT */

#if defined(CONFIG_PTP_CLOCK_NXP_NETC)
/**
 * @brief PTP clock initialization.
 *
 * @param dev PTP clock device.
 * @return 0 on success, negative errno code on failure.
 */
int ptp_clock_nxp_netc_init(const struct device *dev);
#endif

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_NXP_IMX_NETC_H__ */
