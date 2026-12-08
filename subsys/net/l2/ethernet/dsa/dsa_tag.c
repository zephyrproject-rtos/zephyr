/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_dsa_tag, CONFIG_NET_DSA_LOG_LEVEL);

#include <zephyr/net/ethernet.h>
#include <zephyr/net/dsa_core.h>
#include <zephyr/net/dsa_tag.h>

struct net_if *dsa_tag_recv(struct net_if *iface, struct net_pkt *pkt)
{
	const struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	const struct dsa_switch_context *dsa_switch_ctx = eth_ctx->dsa_switch_ctx;

	/* Without a tag protocol the host ethernet driver handles the packet */
	if (dsa_switch_ctx->tag == NULL) {
		return iface;
	}

	return dsa_switch_ctx->tag->recv(iface, pkt);
}

struct net_pkt *dsa_tag_xmit(struct net_if *iface, struct net_pkt *pkt)
{
	const struct device *dev = net_if_get_device(iface);
	const struct dsa_switch_context *dsa_switch_ctx = dev->data;

	if (dsa_switch_ctx->tag == NULL) {
		/* Here utilize iface field to store origin user port iface.
		 * Host ethernet driver needs to handle then.
		 */
		pkt->iface = iface;
		return pkt;
	}

	return dsa_switch_ctx->tag->xmit(iface, pkt);
}
