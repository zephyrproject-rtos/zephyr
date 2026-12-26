/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_dsa_port, CONFIG_NET_DSA_LOG_LEVEL);

#include <zephyr/net/ethernet.h>
#include <zephyr/net/phy.h>
#include <zephyr/net/dsa_core.h>
#include <zephyr/net/dsa_tag.h>

#if defined(CONFIG_NET_INTERFACE_NAME_LEN)
#define INTERFACE_NAME_LEN CONFIG_NET_INTERFACE_NAME_LEN
#else
#define INTERFACE_NAME_LEN 10
#endif

int dsa_port_initialize(const struct device *dev)
{
	const struct dsa_port_config *cfg = dev->config;
	struct dsa_switch_context *dsa_switch_ctx = dev->data;
	struct net_if *iface = net_if_lookup_by_dev(dev);
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	struct ethernet_context *eth_ctx_conduit = NULL;
	int err = 0;

	dsa_switch_ctx->init_ports++;

	/* Find the connection of conduit port and cpu port */
	if (dsa_switch_ctx->iface_conduit == NULL && cfg->ethernet_connection != NULL) {
		dsa_switch_ctx->iface_conduit = net_if_lookup_by_dev(cfg->ethernet_connection);
		if (dsa_switch_ctx->iface_conduit == NULL) {
			LOG_ERR("DSA: Conduit iface NOT found!");
		}

		/* The tag protocol of the switch is the one of its cpu port */
		eth_ctx->dsa_port = DSA_CPU_PORT;
		dsa_switch_ctx->tag = cfg->tag;

		/* Provide DSA information to the conduit port */
		eth_ctx_conduit = net_if_l2_data(dsa_switch_ctx->iface_conduit);
		if (eth_ctx_conduit != NULL) {
			eth_ctx_conduit->dsa_switch_ctx = dsa_switch_ctx;
			eth_ctx_conduit->dsa_port = DSA_CONDUIT_PORT;
		}
	}

	if (cfg->ethernet_connection == NULL) {
		eth_ctx->dsa_port = DSA_USER_PORT;
		eth_ctx->dsa_switch_ctx = dsa_switch_ctx;
		dsa_switch_ctx->iface_user[cfg->port_idx] = iface;
	}

	if (dsa_switch_ctx->dapi->port_init != NULL) {
		err = dsa_switch_ctx->dapi->port_init(dev);
		if (err != 0) {
			goto out;
		}
	}

out:
	/* All ports are initialized. May need switch setup. */
	if (dsa_switch_ctx->init_ports == dsa_switch_ctx->num_ports) {
		if (dsa_switch_ctx->dapi->switch_setup != NULL) {
			err = dsa_switch_ctx->dapi->switch_setup(dsa_switch_ctx);
		}
	}

	return err;
}

static void dsa_port_phylink_change(const struct device *phydev, struct phy_link_state *state,
				    void *user_data)
{
	struct net_if *iface = (struct net_if *)user_data;
	const struct device *dev = net_if_get_device(iface);
	struct dsa_switch_context *dsa_switch_ctx = dev->data;

	if (dsa_switch_ctx->dapi->port_phylink_change != NULL) {
		dsa_switch_ctx->dapi->port_phylink_change(phydev, state, dev);
	}

	net_eth_carrier_set(iface, state->is_up);
}

static void dsa_port_iface_init(struct net_if *iface)
{
	static unsigned int dsa_iface_idx;

	const struct device *dev = net_if_get_device(iface);
	const struct dsa_port_config *cfg = dev->config;
	char name[INTERFACE_NAME_LEN];
	uint8_t mac_addr[6] = {0};
	int ret;

	/* Set interface name */
	snprintk(name, sizeof(name), "swp%u", dsa_iface_idx);
	dsa_iface_idx++;
	net_if_set_name(iface, name);

	ret = net_eth_mac_load(&cfg->mcfg, mac_addr);
	if (ret >= 0) {
		/* only set MAC address if successfully loaded, this way we won't overwrite a valid
		 * MAC address, that might be already set by the dsa switch.
		 */
		net_if_set_link_addr(iface, mac_addr, sizeof(mac_addr), NET_LINK_ETHERNET);
	}

	if (cfg->ethernet_connection != NULL) {
		/* DSA CPU port used only for DSA management */
		net_if_flag_clear(iface, NET_IF_IPV4);
		net_if_flag_clear(iface, NET_IF_IPV6);

		net_if_carrier_off(iface);
		return;
	}

	/*
	 * Initialize ethernet context 'work' for this iface to
	 * be able to monitor the carrier status.
	 */
	ethernet_init(iface);

	/* Do not start the interface until link is up */
	net_if_carrier_off(iface);

	if (!device_is_ready(cfg->phy_dev)) {
		LOG_ERR("PHY device (%p) is not ready, cannot init iface", cfg->phy_dev);
		return;
	}

	phy_link_callback_set(cfg->phy_dev, dsa_port_phylink_change, (void *)iface);
}

static const struct device *dsa_port_get_phy(const struct device *dev,
					     struct net_if *iface __unused)
{
	const struct dsa_port_config *cfg = dev->config;

	return cfg->phy_dev;
}

#ifdef CONFIG_NET_L2_PTP_TIMESTAMPING
const struct device *dsa_port_get_ptp_clock(const struct device *dev,
					    struct net_if *iface __unused)
{
	const struct dsa_port_config *cfg = dev->config;

	return cfg->ptp_clock;
}
#endif

static enum ethernet_hw_caps dsa_port_get_capabilities(const struct device *dev,
						       struct net_if *iface __unused)
{
	struct dsa_switch_context *dsa_switch_ctx = dev->data;

	if (dsa_switch_ctx->dapi->get_capabilities == NULL) {
		return (enum ethernet_hw_caps)0;
	}

	return dsa_switch_ctx->dapi->get_capabilities(dev);
}

static int dsa_set_config(const struct device *dev,
			  struct net_if *iface __unused,
			  enum ethernet_config_type type,
			  const struct ethernet_config *config)
{
	struct dsa_switch_context *dsa_switch_ctx = dev->data;

	if (!dsa_switch_ctx->dapi->set_config) {
		return -ENOTSUP;
	}

	return dsa_switch_ctx->dapi->set_config(dev, type, config);
}

static int dsa_get_config(const struct device *dev,
			  struct net_if *iface __unused,
			  enum ethernet_config_type type,
			  struct ethernet_config *config)
{
	struct dsa_switch_context *dsa_switch_ctx = dev->data;

	/* A switch that forwards for its bridged ports does so between its own
	 * ports, and not to those of another switch
	 */
	if (IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_HW_OFFLOAD) &&
	    type == ETHERNET_CONFIG_TYPE_BRIDGE_HW_DOMAIN) {
		config->bridge_hw_domain = dsa_switch_ctx;

		return 0;
	}

	if (!dsa_switch_ctx->dapi->get_config) {
		return -ENOTSUP;
	}

	return dsa_switch_ctx->dapi->get_config(dev, type, config);
}

/* Done at start, as the conduit can be initialized after the port */
static void dsa_port_inherit_mac(struct dsa_switch_context *dsa_switch_ctx, struct net_if *iface)
{
	const struct net_linkaddr *addr = net_if_get_link_addr(iface);
	const struct net_linkaddr *conduit_addr;
	int ret;

	if (addr->len == NET_ETH_ADDR_LEN &&
	    net_eth_is_addr_valid((struct net_eth_addr *)addr->addr)) {
		return;
	}

	if (dsa_switch_ctx->iface_conduit == NULL) {
		return;
	}

	conduit_addr = net_if_get_link_addr(dsa_switch_ctx->iface_conduit);
	if (conduit_addr->len != NET_ETH_ADDR_LEN) {
		return;
	}

	ret = net_if_set_link_addr(iface, conduit_addr->addr, conduit_addr->len, NET_LINK_ETHERNET);
	if (ret < 0) {
		LOG_ERR("Cannot set the MAC address of the conduit on iface %d (%d)",
			net_if_get_by_iface(iface), ret);
	}
}

static int dsa_port_start(const struct device *dev, struct net_if *iface)
{
	struct dsa_switch_context *dsa_switch_ctx = dev->data;

	dsa_port_inherit_mac(dsa_switch_ctx, iface);

	if (dsa_switch_ctx->dapi->port_enable == NULL) {
		return 0;
	}

	return dsa_switch_ctx->dapi->port_enable(dev);
}

static int dsa_port_stop(const struct device *dev, struct net_if *iface __unused)
{
	struct dsa_switch_context *dsa_switch_ctx = dev->data;

	if (dsa_switch_ctx->dapi->port_disable == NULL) {
		return 0;
	}

	return dsa_switch_ctx->dapi->port_disable(dev);
}

DEVICE_API(ethernet, dsa_eth_api) = {
	.iface_api.init = dsa_port_iface_init,
	.start = dsa_port_start,
	.stop = dsa_port_stop,
	.get_phy = dsa_port_get_phy,
	.send = dsa_xmit,
#ifdef CONFIG_NET_L2_PTP_TIMESTAMPING
	.get_ptp_clock = dsa_port_get_ptp_clock,
#endif
	.get_capabilities = dsa_port_get_capabilities,
	.set_config = dsa_set_config,
	.get_config = dsa_get_config,
};
