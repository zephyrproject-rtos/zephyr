/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_ETHERNET_DSA_DSA_RENESAS_RA_ESWM_PRIV_H_
#define ZEPHYR_DRIVERS_ETHERNET_DSA_DSA_RENESAS_RA_ESWM_PRIV_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/util.h>
#include "r_layer3_switch.h"

#define ESWM_NODE        DT_INST(0, renesas_ra_eswm_dsa)
#define ESWM_SWITCH_NODE DT_INST(0, renesas_ra_eswm_switch)

/* The CPU port has an ethernet phandle to the conduit, the user ports do not */
#define ESWM_PORT_IS_CPU(port)   DT_NODE_HAS_PROP(port, ethernet)
#define ESWM_PORT_IS_USER(port)  COND_CODE_1(ESWM_PORT_IS_CPU(port), (0), (1))
#define ESWM_USER_PORT_BIT(port) COND_CODE_1(ESWM_PORT_IS_USER(port), (BIT(DT_REG_ADDR(port))), (0))

/* Ethernet ports used as user ports */
#define ESWM_USER_PORT_MASK                                                                        \
	(DT_FOREACH_CHILD_STATUS_OKAY_SEP(ESWM_SWITCH_NODE, ESWM_USER_PORT_BIT, (|)))

/* FSP supports one descriptor per frame, so a buffer holds a full frame */
#define ESWM_BUF_SIZE 1536

#if defined(CONFIG_NOCACHE_MEMORY)
#define __eswm_desc __nocache __aligned(32)
#define __eswm_buf  __nocache __aligned(32)
#else /* CONFIG_NOCACHE_MEMORY */
#define __eswm_desc __aligned(32)
#define __eswm_buf  __aligned(32)
#endif /* CONFIG_NOCACHE_MEMORY */

struct eswm_port_config {
	const struct pinctrl_dev_config *pin_cfg;
	/* Ethernet port number */
	uint8_t channel;
	uint8_t phy_conn_type;
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	const struct device *ptp_clock;
	/* gPTP timer number of ptp_clock */
	uint8_t ptp_timer;
#endif /* CONFIG_ETH_RENESAS_RA_PTP */
};

struct eswm_port_data {
	struct net_if *iface;
	uint8_t mac_addr[NET_ETH_ADDR_LEN];
	bool phy_link_up;
};

struct eswm_port {
	const struct eswm_port_config *config;
	struct eswm_port_data *data;
};

/* User port of each Ethernet port number, NULL if the port is not a user port */
extern struct eswm_port *const eswm_ports[BSP_FEATURE_ETHER_NUM_CHANNELS];

static inline R_RMAC0_Type *eswm_rmac_reg(uint8_t channel)
{
	return (R_RMAC0_Type *)(R_RMAC0_BASE + ((R_RMAC1_BASE - R_RMAC0_BASE) * channel));
}

/* CPU data path: descriptor queues shared by all user ports */

/* Creates the queues and starts reception, call after R_LAYER3_SWITCH_Open() */
int eswm_gwca_init(ether_switch_ctrl_t *ctrl);

/* Adds the data path callback to port_cfg, call for every ConfigurePort of a user port */
void eswm_gwca_port_cfg(uint8_t channel, layer3_switch_port_cfg_t *port_cfg);

/* Sends pkt out of port, returns when the frame left the CPU queue */
int eswm_gwca_tx(const struct eswm_port *port, struct net_pkt *pkt);

#if defined(CONFIG_ETH_RENESAS_RA_PTP)

/* Creates the TX timestamp queues */
int eswm_ptp_init(ether_switch_ctrl_t *ctrl);

/* Sets the RX timestamp of pkt from its descriptor */
void eswm_ptp_rx_timestamp(const struct eswm_port *port, const layer3_switch_descriptor_t *desc,
			   struct net_pkt *pkt);

/* Requests a TX timestamp in desc if pkt needs one, returns true when requested */
bool eswm_ptp_tx_request(const struct eswm_port *port, struct net_pkt *pkt,
			 layer3_switch_descriptor_t *desc);

/* Passes the TX timestamp requested in desc to the network stack, call after the TX completed */
void eswm_ptp_tx_timestamp(const struct eswm_port *port, struct net_pkt *pkt,
			   const layer3_switch_descriptor_t *desc);

/* Selects the RX timestamp timer, call in ETHA CONFIG mode */
void eswm_ptp_timer_set(const struct eswm_port *port);

#else

static inline int eswm_ptp_init(ether_switch_ctrl_t *ctrl)
{
	ARG_UNUSED(ctrl);

	return 0;
}

static inline void eswm_ptp_rx_timestamp(const struct eswm_port *port,
					 const layer3_switch_descriptor_t *desc,
					 struct net_pkt *pkt)
{
	ARG_UNUSED(port);
	ARG_UNUSED(desc);
	ARG_UNUSED(pkt);
}

static inline bool eswm_ptp_tx_request(const struct eswm_port *port, struct net_pkt *pkt,
				       layer3_switch_descriptor_t *desc)
{
	ARG_UNUSED(port);
	ARG_UNUSED(pkt);
	ARG_UNUSED(desc);

	return false;
}

static inline void eswm_ptp_tx_timestamp(const struct eswm_port *port, struct net_pkt *pkt,
					 const layer3_switch_descriptor_t *desc)
{
	ARG_UNUSED(port);
	ARG_UNUSED(pkt);
	ARG_UNUSED(desc);
}

static inline void eswm_ptp_timer_set(const struct eswm_port *port)
{
	ARG_UNUSED(port);
}

#endif /* CONFIG_ETH_RENESAS_RA_PTP */

#endif /* ZEPHYR_DRIVERS_ETHERNET_DSA_DSA_RENESAS_RA_ESWM_PRIV_H_ */
