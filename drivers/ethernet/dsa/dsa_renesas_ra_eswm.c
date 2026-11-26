/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Renesas RA Ethernet Switch Module (ESWM) DSA driver.
 *
 * The renesas,ra-eswm-dsa node is the switch core and the conduit. Its
 * renesas,ra-eswm-switch child holds the DSA ports: each Ethernet port is a
 * user port, and the CPU port links the switch to the conduit. The user ports
 * share the CPU descriptor queues, see dsa_renesas_ra_eswm_gwca.c. Frames are
 * not forwarded between the ports, every port forwards only to the CPU.
 */

#include <errno.h>
#include <string.h>
#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/renesas_ra_cgc.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/ethernet/dsa_tag_proto.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/dsa_core.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/util.h>
#include "r_layer3_switch.h"
#include "../eth_renesas_ra_rmac.h"
#include "dsa_renesas_ra_eswm_priv.h"

#define DT_DRV_COMPAT renesas_ra_eswm_dsa

LOG_MODULE_REGISTER(dsa_renesas_ra_eswm, CONFIG_ETHERNET_LOG_LEVEL);

#define ETHPHYCLK_25MHZ MHZ(25)
#define ETHPHYCLK_50MHZ MHZ(50)

/* Index of phy-connection-type in ethernet-controller.yaml */
#define ESWM_PHY_CONN_MII   0
#define ESWM_PHY_CONN_RMII  1
#define ESWM_PHY_CONN_GMII  2
#define ESWM_PHY_CONN_RGMII 3

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(renesas_ra_eswm_dsa) == 1, "only one ESWM is supported");
BUILD_ASSERT(DT_SAME_NODE(DT_PARENT(ESWM_SWITCH_NODE), ESWM_NODE),
	     "renesas,ra-eswm-switch must be a child of the renesas,ra-eswm-dsa node");

/* gPTP timer number from the ptp-clock property, 0 if there is none */
#define ESWM_PTP_CLOCK_NODE(port) DT_PHANDLE(port, ptp_clock)
#define ESWM_PTP_TIMER_OF_CLOCK(clock)                                                             \
	COND_CODE_1(DT_NODE_HAS_COMPAT(clock, renesas_ra_gptp_timer), (DT_REG_ADDR(clock)), (0))
#define ESWM_PORT_PTP_TIMER(port)                                                                  \
	COND_CODE_1(DT_NODE_HAS_PROP(port, ptp_clock),                                             \
		    (ESWM_PTP_TIMER_OF_CLOCK(ESWM_PTP_CLOCK_NODE(port))), (0))

struct eswm_dsa_config {
	const struct device *gwcaclk_dev;
	const struct device *pclk_dev;
	const struct device *eswclk_dev;
	const struct device *ethphyclk_dev;
	struct clock_control_ra_subsys_cfg ethphyclk_subsys;
	bool ethphyclk_enable;
	const struct pinctrl_dev_config *pin_cfg;
	struct net_eth_mac_config mcfg;
	void (*en_irq)(void);
};

struct eswm_dsa_data {
	layer3_switch_instance_ctrl_t *fsp_ctrl;
	ether_switch_cfg_t *fsp_cfg;
};

extern void layer3_switch_gwdi_isr(void);

/* NULL for the CPU port */
static inline struct eswm_port *eswm_port_get(const struct device *dev)
{
	const struct dsa_port_config *cfg = dev->config;

	return cfg->prv_config;
}

static void eswm_switch_cb(ether_switch_callback_args_t *args)
{
	ARG_UNUSED(args);
}

static void eswm_port_mii_setting(const struct eswm_port *port)
{
	uint8_t channel = port->config->channel;
	uint8_t phymode = BIT(R_PMISC_PFENET_PHYMODE0_Pos + channel);
	volatile uint32_t *p_miicr_register = &(R_ESWM->MIICR0) + channel;

	/* PHYMODE selects MII, otherwise RMII */
	if (port->config->phy_conn_type == ESWM_PHY_CONN_MII) {
		R_PMISC->PFENET = (uint8_t)(R_PMISC->PFENET | phymode);
	} else {
		R_PMISC->PFENET = (uint8_t)(R_PMISC->PFENET & ~phymode);
	}

	switch (port->config->phy_conn_type) {
	case ESWM_PHY_CONN_MII:
	case ESWM_PHY_CONN_GMII:
		*p_miicr_register = 0;
		break;
	case ESWM_PHY_CONN_RMII:
		*p_miicr_register = 2;
		break;
	case ESWM_PHY_CONN_RGMII:
		*p_miicr_register = (R_ESWM_MIICR0_TXCIDE_Msk | 1);

		/* Enable TXC generation */
		R_ESWM->MIIRR = R_ESWM->MIIRR | (1 << (R_ESWM_MIIRR_RGRST_Pos + channel));
		break;
	default:
		LOG_ERR("Port %u: unsupported phy-connection-type", channel);
		break;
	}
}

/* Receive unicast to the port address, multicast and broadcast, without a broadcast storm filter */
static void eswm_port_rx_filter_set(const struct eswm_port *port)
{
	R_RMAC0_Type *rmac = eswm_rmac_reg(port->config->channel);
	uint32_t mrafc = rmac->MRAFC;

	mrafc |= R_RMAC0_MRAFC_MCENE_Msk | R_RMAC0_MRAFC_MCENP_Msk;
	mrafc |= R_RMAC0_MRAFC_BCENE_Msk | R_RMAC0_MRAFC_BCENP_Msk;
	mrafc &= ~(R_RMAC0_MRAFC_BSTENE_Msk | R_RMAC0_MRAFC_BSTENP_Msk);
	rmac->MRAFC = mrafc;
}

/* Sets the port address and the forwarding to the CPU */
static int eswm_port_configure(struct eswm_port *port, bool to_cpu)
{
	const struct device *eswm_dev = DEVICE_DT_GET(ESWM_NODE);
	struct eswm_dsa_data *eswm_data = eswm_dev->data;
	layer3_switch_port_cfg_t port_cfg = {
		.p_mac_address = port->data->mac_addr,
		.forwarding_to_cpu_enable = to_cpu,
	};
	fsp_err_t fsp_err;

	eswm_gwca_port_cfg(port->config->channel, &port_cfg);

	fsp_err = R_LAYER3_SWITCH_ConfigurePort(eswm_data->fsp_ctrl, port->config->channel,
						&port_cfg);

	return (fsp_err == FSP_SUCCESS) ? 0 : -EIO;
}

/* DSA switch API */

static int eswm_port_init(const struct device *dev)
{
	const struct dsa_port_config *cfg = dev->config;
	struct eswm_port *port = cfg->prv_config;
	struct eswm_port_data *data;
	int ret;

	if (port == NULL) {
		/* CPU port */
		return 0;
	}

	data = port->data;

	if (!device_is_ready(DEVICE_DT_GET(ESWM_NODE))) {
		LOG_ERR("ESWM is not ready");
		return -ENODEV;
	}

	ret = pinctrl_apply_state(port->config->pin_cfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	/* The interface address is written to the RMAC again at link up */
	(void)net_eth_mac_load(&cfg->mcfg, data->mac_addr);

	eswm_port_mii_setting(port);

	/* Set last, the RX thread delivers to the user ports that have an interface */
	data->iface = net_if_lookup_by_dev(dev);

	return 0;
}

/* The DSA core sets the carrier after this */
static void eswm_port_phylink_change(const struct device *phy_dev, struct phy_link_state *state,
				     const struct device *dev)
{
	struct eswm_port *port = eswm_port_get(dev);
	struct eswm_port_data *data;
	struct net_linkaddr *lladdr;
	R_RMAC0_Type *rmac;
	uint8_t channel;

	ARG_UNUSED(phy_dev);

	if (port == NULL) {
		return;
	}

	data = port->data;
	channel = port->config->channel;
	rmac = eswm_rmac_reg(channel);

	if (!state->is_up) {
		if (data->phy_link_up) {
			data->phy_link_up = false;
			if (eswm_port_configure(port, false) < 0) {
				LOG_ERR("Port %u: failed to stop reception", channel);
			}
		}
		return;
	}

	/* ConfigurePort writes this address to the RMAC, keep it equal to the interface's */
	lladdr = net_if_get_link_addr(data->iface);
	if ((lladdr != NULL) && (lladdr->len == NET_ETH_ADDR_LEN)) {
		memcpy(data->mac_addr, lladdr->addr, NET_ETH_ADDR_LEN);
	}

	/* Change ETHA to config mode */
	r_rmac_phy_set_operation_mode(channel, RENESAS_RA_ETHA_DISABLE_MODE);
	r_rmac_phy_set_operation_mode(channel, RENESAS_RA_ETHA_CONFIG_MODE);

	switch (state->speed) {
	case LINK_HALF_10BASE:
	case LINK_FULL_10BASE:
		rmac->MPIC_b.LSC = RENESAS_RA_MPIC_LSC_10;
		break;
	case LINK_HALF_100BASE:
	case LINK_FULL_100BASE:
		rmac->MPIC_b.LSC = RENESAS_RA_MPIC_LSC_100;
		break;
	case LINK_HALF_1000BASE:
	case LINK_FULL_1000BASE:
		rmac->MPIC_b.LSC = RENESAS_RA_MPIC_LSC_1000;
		break;
	default:
		LOG_DBG("Phy link speed is not supported");
		break;
	}

	/* RX timestamp timer, MTRC is only writable in CONFIG mode */
	eswm_ptp_timer_set(port);

	/* Change ETHA to operation mode */
	r_rmac_phy_set_operation_mode(channel, RENESAS_RA_ETHA_DISABLE_MODE);
	r_rmac_phy_set_operation_mode(channel, RENESAS_RA_ETHA_OPERATION_MODE);

	eswm_port_rx_filter_set(port);

	if (eswm_port_configure(port, true) < 0) {
		LOG_ERR("Port %u: failed to start reception", channel);
		return;
	}

	data->phy_link_up = true;
}

static enum ethernet_hw_caps eswm_port_get_capabilities(const struct device *dev)
{
	ARG_UNUSED(dev);

	return ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE | ETHERNET_LINK_1000BASE;
}

static struct dsa_api eswm_dsa_api = {
	.port_init = eswm_port_init,
	.port_phylink_change = eswm_port_phylink_change,
	.get_capabilities = eswm_port_get_capabilities,
};

/* Conduit */

static void eswm_dsa_conduit_iface_init(struct net_if *iface)
{
	const struct eswm_dsa_config *config = net_if_get_device(iface)->config;
	uint8_t mac_addr[NET_ETH_ADDR_LEN];

	/* The conduit sends nothing with its own address */
	if (net_eth_mac_load(&config->mcfg, mac_addr) >= 0) {
		net_if_set_link_addr(iface, mac_addr, sizeof(mac_addr), NET_LINK_ETHERNET);
	}

	ethernet_init(iface);
}

static enum ethernet_hw_caps eswm_dsa_conduit_get_capabilities(const struct device *dev,
								 struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return (enum ethernet_hw_caps)0;
}

/*
 * Without a tag, dsa_xmit() passes the sender's packet itself with the user
 * port interface set, so a TX timestamp lands on the packet gPTP waits for.
 */
static int eswm_dsa_conduit_send(const struct device *dev, struct net_pkt *pkt)
{
	struct net_if *iface = net_pkt_iface(pkt);
	const struct ethernet_context *ctx = net_if_l2_data(iface);

	ARG_UNUSED(dev);

	if ((ctx == NULL) || (ctx->dsa_port != DSA_USER_PORT)) {
		LOG_DBG("No user port to send to");
		return -EINVAL;
	}

	return eswm_gwca_tx(eswm_port_get(net_if_get_device(iface)), pkt);
}

static int eswm_dsa_init(const struct device *dev)
{
	struct eswm_dsa_data *data = dev->data;
	const struct eswm_dsa_config *config = dev->config;
	uint32_t gwcaclk = 0U;
	uint32_t pclk = 0U;
	uint32_t eswclk = 0U;
	uint32_t phy_ref_rate = 0U;
	fsp_err_t fsp_err;
	int ret;

	(void)clock_control_get_rate(config->gwcaclk_dev, NULL, &gwcaclk);
	(void)clock_control_get_rate(config->pclk_dev, NULL, &pclk);
	(void)clock_control_get_rate(config->eswclk_dev, NULL, &eswclk);

	/* ESWCLK at most 1.5 times GWCACLK, PCLK below both */
	if (((2U * eswclk) > (3U * gwcaclk)) || (eswclk <= pclk) || (gwcaclk <= pclk)) {
		LOG_ERR("ESWM clock invalid");
		return -EIO;
	}

	fsp_err = R_LAYER3_SWITCH_Open(data->fsp_ctrl, data->fsp_cfg);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("ESWM open failed, err=%d", fsp_err);
		return -EIO;
	}

	if (config->ethphyclk_enable) {
		(void)clock_control_get_rate(config->ethphyclk_dev, NULL, &phy_ref_rate);
		if ((phy_ref_rate != ETHPHYCLK_25MHZ) && (phy_ref_rate != ETHPHYCLK_50MHZ)) {
			LOG_DBG("ETHPHYCLK %u Hz is not 25 or 50 MHz", phy_ref_rate);
		}

		ret = pinctrl_apply_state(config->pin_cfg, PINCTRL_STATE_DEFAULT);
		if (ret < 0) {
			return ret;
		}

		ret = clock_control_on(config->ethphyclk_dev,
				       (clock_control_subsys_t)&config->ethphyclk_subsys);
		if (ret < 0) {
			LOG_DBG("Failed to start ETHPHYCLK, err=%d", ret);
		}
	} else {
		(void)clock_control_off(config->ethphyclk_dev,
					(clock_control_subsys_t)&config->ethphyclk_subsys);
	}

	ret = eswm_gwca_init((ether_switch_ctrl_t *)data->fsp_ctrl);
	if (ret < 0) {
		return ret;
	}

	config->en_irq();

	return 0;
}

static DEVICE_API(ethernet, eswm_dsa_conduit_api) = {
	.iface_api.init = eswm_dsa_conduit_iface_init,
	.get_capabilities = eswm_dsa_conduit_get_capabilities,
	.send = eswm_dsa_conduit_send,
};

#define ESWM_GPTP_TIMER_NUMBER_ENTRY(port)                                                         \
	IF_ENABLED(ESWM_PORT_IS_USER(port),                                                        \
		   ([DT_REG_ADDR(port)] = ESWM_PORT_PTP_TIMER(port),))

PINCTRL_DT_INST_DEFINE(0);

static void eswm_dsa_init_irq(void)
{
	R_ICU->IELSR_b[DT_INST_IRQ_BY_NAME(0, gwdi, irq)].IELS =
		BSP_PRV_IELS_ENUM(EVENT_ETHER_GWDI0);
	IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, gwdi, irq), DT_INST_IRQ_BY_NAME(0, gwdi, priority),
		    layer3_switch_gwdi_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQ_BY_NAME(0, gwdi, irq));
}

/* Each port forwards only to the CPU */
static layer3_switch_extended_cfg_t eswm_ext_cfg = {
	.p_ether_phy_instances = {NULL, NULL},
	.fowarding_target_port_masks = {LAYER3_SWITCH_PORT_BITMASK_PORT2,
					LAYER3_SWITCH_PORT_BITMASK_PORT2},
	.gptp_timer_numbers = {DT_FOREACH_CHILD_STATUS_OKAY(ESWM_SWITCH_NODE,
							     ESWM_GPTP_TIMER_NUMBER_ENTRY)},
};
static layer3_switch_instance_ctrl_t eswm_ctrl;
static ether_switch_cfg_t eswm_cfg = {
	.channel = 0,
	.p_extend = &eswm_ext_cfg,
	.p_callback = eswm_switch_cb,
	.p_context = (void *)DEVICE_DT_INST_GET(0),
	.irq = DT_INST_IRQ_BY_NAME(0, gwdi, irq),
	.ipl = DT_INST_IRQ_BY_NAME(0, gwdi, priority),
};
static struct eswm_dsa_data eswm_dsa_data = {
	.fsp_ctrl = &eswm_ctrl,
	.fsp_cfg = &eswm_cfg,
};
static const struct eswm_dsa_config eswm_dsa_config = {
	.gwcaclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, gwcaclk)),
	.pclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, pclk)),
	.eswclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, eswclk)),
	.ethphyclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, ethphyclk)),
	.ethphyclk_subsys.mstp = (uint32_t)DT_INST_CLOCKS_CELL_BY_NAME(0, ethphyclk, mstp),
	.ethphyclk_subsys.stop_bit = DT_INST_CLOCKS_CELL_BY_NAME(0, ethphyclk, stop_bit),
	.ethphyclk_enable = DT_INST_PROP(0, renesas_ethphyclk_output),
	.pin_cfg = PINCTRL_DT_INST_DEV_CONFIG_GET(0),
	.mcfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(0),
	.en_irq = eswm_dsa_init_irq,
};
ETH_NET_DEVICE_DT_INST_DEFINE(0, eswm_dsa_init, NULL, &eswm_dsa_data, &eswm_dsa_config,
			      CONFIG_ETH_INIT_PRIORITY, &eswm_dsa_conduit_api, NET_ETH_MTU);

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT renesas_ra_eswm_switch

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
#define ESWM_PTP_CLOCK_DEV(port)                                                                   \
	COND_CODE_1(DT_NODE_HAS_PROP(port, ptp_clock),                                             \
		    (DEVICE_DT_GET_OR_NULL(ESWM_PTP_CLOCK_NODE(port))), (NULL))
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

/* ptp-clock must point to a gPTP timer of this ESWM */
#define ESWM_PTP_CLOCK_CHECK_COMPAT(port)                                                          \
	COND_CODE_1(DT_NODE_HAS_COMPAT(ESWM_PTP_CLOCK_NODE(port), renesas_ra_gptp_timer),          \
		    (BUILD_ASSERT(DT_SAME_NODE(DT_PARENT(DT_PARENT(ESWM_PTP_CLOCK_NODE(port))),    \
					       ESWM_NODE),                                         \
				  "ptp-clock must be a gPTP timer of the same ESWM");),            \
		    (BUILD_ASSERT(0, "ptp-clock must point to a renesas,ra-gptp-timer node");))

#define ESWM_PTP_CLOCK_CHECK(port)                                                                 \
	COND_CODE_1(DT_NODE_HAS_PROP(port, ptp_clock), (ESWM_PTP_CLOCK_CHECK_COMPAT(port)), ())

#define ESWM_USER_PORT_DEFINE(port)                                                                \
	BUILD_ASSERT(DT_REG_ADDR(port) < BSP_FEATURE_ETHER_NUM_CHANNELS,                           \
		     "user port reg must be an Ethernet port number");                             \
	BUILD_ASSERT(DT_NODE_HAS_PROP(port, phy_handle), "user port needs phy-handle");            \
	BUILD_ASSERT(DT_NODE_HAS_PROP(port, phy_connection_type),                                  \
		     "user port needs phy-connection-type");                                       \
	BUILD_ASSERT(ESWM_PORT_PTP_TIMER(port) < BSP_FEATURE_ESWM_GPTP_TIMER_NUM,                  \
		     "ptp-clock is not a gPTP timer of this device");                              \
	ESWM_PTP_CLOCK_CHECK(port)                                                                 \
                                                                                                   \
	PINCTRL_DT_DEFINE(port);                                                                   \
	static struct eswm_port_data eswm_##port##_data;                                           \
	static const struct eswm_port_config eswm_##port##_config = {                              \
		.pin_cfg = PINCTRL_DT_DEV_CONFIG_GET(port),                                        \
		.channel = DT_REG_ADDR(port),                                                      \
		.phy_conn_type = DT_ENUM_IDX(port, phy_connection_type),                           \
		IF_ENABLED(CONFIG_ETH_RENESAS_RA_PTP,                                              \
			   (.ptp_clock = ESWM_PTP_CLOCK_DEV(port),                                 \
			    .ptp_timer = ESWM_PORT_PTP_TIMER(port),))                              \
	};                                                                                         \
	static struct eswm_port eswm_##port = {                                                    \
		.config = &eswm_##port##_config,                                                   \
		.data = &eswm_##port##_data,                                                       \
	};

#define ESWM_CPU_PORT_CHECK(port)                                                                  \
	BUILD_ASSERT(DT_REG_ADDR(port) == BSP_FEATURE_ESWM_GWCA_PORT,                              \
		     "CPU port reg must be the ESWM CPU port number");                             \
	BUILD_ASSERT(DT_SAME_NODE(DT_PHANDLE(port, ethernet), ESWM_NODE),                          \
		     "CPU port ethernet must point to the parent ESWM");

#define ESWM_DSA_PORT_INIT(port, n)                                                                \
	COND_CODE_1(ESWM_PORT_IS_CPU(port), (ESWM_CPU_PORT_CHECK(port)),                           \
		    (ESWM_USER_PORT_DEFINE(port)))                                                 \
	/* The CPU port has no tag, the port number travels in the descriptor */                   \
	BUILD_ASSERT(DT_PROP_OR(port, dsa_tag_protocol, DSA_TAG_PROTO_NOTAG) ==                    \
			     DSA_TAG_PROTO_NOTAG,                                                  \
		     "only DSA_TAG_PROTO_NOTAG is supported");                                     \
	static struct dsa_port_config eswm_##port##_dsa_config = {                                 \
		.mcfg = NET_ETH_MAC_DT_CONFIG_INIT(port),                                          \
		.port_idx = DT_REG_ADDR(port),                                                     \
		.phy_dev = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, phy_handle)),                    \
		.phy_mode = DT_PROP_OR(port, phy_connection_type, ""),                             \
		.tag_proto = DSA_TAG_PROTO_NOTAG,                                                  \
		.ethernet_connection = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, ethernet)),          \
		IF_ENABLED(CONFIG_ETH_RENESAS_RA_PTP, (.ptp_clock = ESWM_PTP_CLOCK_DEV(port),))    \
		.prv_config = COND_CODE_1(ESWM_PORT_IS_CPU(port), (NULL), (&eswm_##port)),         \
	};                                                                                         \
	DSA_PORT_INST_INIT(port, n, &eswm_##port##_dsa_config)

#define ESWM_DSA_SWITCH_INIT(n) DSA_SWITCH_INST_INIT(n, &eswm_dsa_api, NULL, ESWM_DSA_PORT_INIT)

DT_INST_FOREACH_STATUS_OKAY(ESWM_DSA_SWITCH_INIT)

#define ESWM_PORT_ENTRY(port)                                                                      \
	IF_ENABLED(ESWM_PORT_IS_USER(port), ([DT_REG_ADDR(port)] = &eswm_##port,))

struct eswm_port *const eswm_ports[BSP_FEATURE_ETHER_NUM_CHANNELS] = {
	DT_FOREACH_CHILD_STATUS_OKAY(ESWM_SWITCH_NODE, ESWM_PORT_ENTRY)};
