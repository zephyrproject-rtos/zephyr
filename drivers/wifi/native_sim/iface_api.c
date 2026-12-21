/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/logging/log.h>

#include <cmdline.h>
#include <posix_native_task.h>

LOG_MODULE_DECLARE(wifi_native_sim, CONFIG_WIFI_LOG_LEVEL);

#include "../../ethernet/eth.h"

#include "internal.h"
#include "iface_api.h"
#include "wifi_drv_api.h"
#include "wifi_drv_priv.h"

#define NET_BUF_TIMEOUT K_MSEC(100)

static bool extra_debug; /* set to true to hex dump the sent pkt */

/* Command-line overrides for the devicetree defaults (like the native TAP
 * ethernet driver): --wifi-if=<name> and --wifi-mac-addr=<mac>.
 */
static const char *if_name_cmd_opt;
static const char *mac_addr_cmd_opt;

static struct net_linkaddr *wifi_get_mac(struct wifi_context *ctx)
{
	memcpy(ctx->ll_addr.addr, ctx->mac_addr, sizeof(ctx->mac_addr));
	ctx->ll_addr.len = sizeof(ctx->mac_addr);

	return &ctx->ll_addr;
}

static struct net_if *get_iface(struct wifi_context *ctx,
				uint16_t vlan_tag)
{
#if defined(CONFIG_NET_VLAN)
	struct net_if *iface;

	iface = net_eth_get_vlan_iface(ctx->iface, vlan_tag);
	if (!iface) {
		return ctx->iface;
	}

	return iface;
#else
	ARG_UNUSED(vlan_tag);

	return ctx->iface;
#endif
}

#if defined(CONFIG_NET_VLAN)
static struct net_pkt *prepare_vlan_pkt(struct wifi_context *ctx,
					int count, uint16_t *vlan_tag, int *status)
{
	struct net_eth_vlan_hdr *hdr = (struct net_eth_vlan_hdr *)ctx->recv;
	struct net_pkt *pkt;
	uint8_t pos;

	if (IS_ENABLED(CONFIG_ETH_NATIVE_TAP_VLAN_TAG_STRIP)) {
		count -= NET_ETH_VLAN_HDR_SIZE;
	}

	pkt = net_pkt_rx_alloc_with_buffer(ctx->iface, count,
					   AF_UNSPEC, 0, NET_BUF_TIMEOUT);
	if (!pkt) {
		*status = -ENOMEM;
		return NULL;
	}

	net_pkt_set_vlan_tci(pkt, ntohs(hdr->vlan.tci));
	*vlan_tag = net_pkt_vlan_tag(pkt);

	pos = 0;

	if (IS_ENABLED(CONFIG_ETH_NATIVE_TAP_VLAN_TAG_STRIP)) {
		if (net_pkt_write(pkt, ctx->recv,
				  2 * sizeof(struct net_eth_addr))) {
			goto error;
		}

		pos = (2 * sizeof(struct net_eth_addr)) + NET_ETH_VLAN_HDR_SIZE;
		count -= (2 * sizeof(struct net_eth_addr));
	}

	if (net_pkt_write(pkt, ctx->recv + pos, count)) {
		goto error;
	}

#if CONFIG_NET_TC_RX_COUNT > 1
	{
		enum net_priority prio;

		prio = net_vlan2priority(net_pkt_vlan_priority(pkt));
		net_pkt_set_priority(pkt, prio);
	}
#endif

	*status = 0;

	LOG_DBG("Recv pkt %p len %d", pkt, count);

	return pkt;

error:
	net_pkt_unref(pkt);
	*status = -ENOBUFS;
	return NULL;
}
#endif

static struct net_pkt *prepare_non_vlan_pkt(struct wifi_context *ctx,
					    int count, int *status)
{
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(ctx->iface, count,
					   AF_UNSPEC, 0, NET_BUF_TIMEOUT);
	if (!pkt) {
		*status = -ENOMEM;
		return NULL;
	}

	if (net_pkt_write(pkt, ctx->recv, count)) {
		net_pkt_unref(pkt);
		*status = -ENOBUFS;
		return NULL;
	}

	*status = 0;

	LOG_DBG("Recv pkt %p len %d", pkt, count);

	return pkt;
}

static int read_data(struct wifi_context *ctx, int fd)
{
	uint16_t vlan_tag = NET_VLAN_TAG_UNSPEC;
	struct net_if *iface;
	struct net_pkt *pkt = NULL;
	int status;
	int count;

	count = wifi_read_data(fd, ctx->recv, sizeof(ctx->recv));
	if (count <= 0) {
		return 0;
	}

#if defined(CONFIG_NET_VLAN)
	{
		struct net_eth_hdr *hdr = (struct net_eth_hdr *)(ctx->recv);

		if (ntohs(hdr->type) == NET_ETH_PTYPE_VLAN) {
			pkt = prepare_vlan_pkt(ctx, count, &vlan_tag, &status);
			if (!pkt) {
				return status;
			}
		} else {
			pkt = prepare_non_vlan_pkt(ctx, count, &status);
			if (!pkt) {
				return status;
			}

			net_pkt_set_vlan_tci(pkt, 0);
		}
	}
#else
	{
		pkt = prepare_non_vlan_pkt(ctx, count, &status);
		if (!pkt) {
			return status;
		}
	}
#endif

	iface = get_iface(ctx, vlan_tag);

	if (net_recv_data(iface, pkt) < 0) {
		net_pkt_unref(pkt);
	}

	return 0;
}

static void wifi_rx(struct wifi_context *ctx)
{
	/* Large enough for the biggest event datagram (assoc with two IE
	 * blobs). A SOCK_DGRAM read truncates anything beyond this.
	 */
	uint8_t evbuf[2 * HOST_WIFI_EVENT_MAX_IES + 64];

	LOG_DBG("Starting RX thread");

	while (1) {
		/* Read whenever the interface is admin-up. This must not depend
		 * on net_if_is_up()/carrier/dormant: EAPOL (the 4-way handshake)
		 * has to be received while the interface is still dormant, before
		 * the connection completes.
		 */
		if (net_if_is_admin_up(ctx->iface)) {
			while (!wifi_wait_data(ctx->dev_fd)) {
				read_data(ctx, ctx->dev_fd);
				k_yield();
			}
		}

		/* Drain events forwarded by the host nl80211 driver (scan done,
		 * and in later stages auth/assoc/etc.). Available once the
		 * supplicant has initialized the host driver.
		 */
		if (ctx->event_fd >= 0) {
			while (!wifi_wait_data(ctx->event_fd)) {
				ssize_t n = wifi_read_data(ctx->event_fd, evbuf, sizeof(evbuf));

				if (n <= 0) {
					break;
				}

				wifi_drv_event_dispatch(ctx, evbuf, (size_t)n);
				k_yield();
			}
		}

		k_sleep(K_MSEC(CONFIG_WIFI_NATIVE_SIM_RX_WAIT_TIME));
	}
}

#if defined(CONFIG_THREAD_MAX_NAME_LEN)
#define THREAD_MAX_NAME_LEN CONFIG_THREAD_MAX_NAME_LEN
#else
#define THREAD_MAX_NAME_LEN 1
#endif

static void create_rx_handler(struct wifi_context *ctx)
{
	k_thread_create(ctx->rx_thread,
			ctx->rx_stack,
			ctx->rx_stack_size,
			(k_thread_entry_t)wifi_rx,
			ctx, NULL, NULL, K_PRIO_COOP(14),
			0, K_NO_WAIT);

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		char name[THREAD_MAX_NAME_LEN];

		snprintk(name, sizeof(name), "wifi_native_sim_rx-%s",
			 ctx->if_name_host);
		k_thread_name_set(ctx->rx_thread, name);
	}
}

void wifi_if_init(struct net_if *iface)
{
	struct wifi_context *ctx = net_if_get_device(iface)->data;
	struct net_linkaddr *ll_addr = wifi_get_mac(ctx);
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);

	eth_ctx->eth_if_type = L2_ETH_IF_TYPE_WIFI;

	/* The iface pointer in context should contain the main interface
	 * if the VLANs are enabled.
	 */
	if (ctx->iface == NULL) {
		ctx->iface = iface;
	}

	ethernet_init(iface);

	if (ctx->init_done) {
		return;
	}

	ctx->init_done = true;

	/* The host event pipe fd is set once the supplicant initializes the
	 * host driver (wifi_drv_init). Until then the RX thread must not poll it.
	 */
	ctx->event_fd = -1;

	ctx->if_index = net_if_get_by_iface(iface);

	/* A --wifi-if=<name> command-line option overrides the devicetree
	 * host-interface property.
	 */
	if (if_name_cmd_opt != NULL) {
		ctx->if_name_host = if_name_cmd_opt;
	}

	/* Fallback MAC: a --wifi-mac-addr=<mac> command-line option wins, else the
	 * devicetree default (a random one, or the static "local-mac-address"
	 * already copied into ctx->mac_addr by the device definition). It is
	 * overridden below with the host interface MAC.
	 */
	if (mac_addr_cmd_opt != NULL) {
		if (net_bytes_from_str(ctx->mac_addr, sizeof(ctx->mac_addr),
				       mac_addr_cmd_opt) < 0) {
			LOG_ERR("Invalid MAC address %s", mac_addr_cmd_opt);
		}
	} else if (ctx->random_mac) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		gen_random_mac(ctx->mac_addr, 0x00, 0x00, 0x5E);

		ctx->mac_addr[3] = 0x00;
		ctx->mac_addr[4] = 0x53;

		/* The TUN/TAP setup script will by default set the MAC address of
		 * the host interface to 00:00:5E:00:53:FF so do not allow that.
		 */
		if (ctx->mac_addr[5] == 0xff) {
			ctx->mac_addr[5] = 0x01;
		}
	}

	LOG_DBG("Interface %p using \"%s\"", iface, ctx->if_name_host);

	/* Use the same MAC as the host interface. The AP associates and
	 * addresses the STA using the host radio MAC, so the Zephyr interface
	 * must share it; otherwise received data frames (incl. the EAPOL 4-way
	 * handshake) are dropped by the Ethernet L2 as "not for me" and frames
	 * we transmit are rejected by the AP. Fall back to the generated MAC if
	 * the host interface cannot be queried.
	 */
	if (wifi_iface_get_mac(ctx->if_name_host, ctx->mac_addr) < 0) {
		LOG_WRN("Cannot read host MAC for %s, using generated address",
			ctx->if_name_host);
	}

	/* Refresh the link address from the (possibly updated) MAC. */
	ll_addr = wifi_get_mac(ctx);

	net_if_set_link_addr(iface, ll_addr->addr, ll_addr->len,
			     NET_LINK_ETHERNET);

	ctx->dev_fd = wifi_iface_create(ctx->if_name_host);
	if (ctx->dev_fd < 0) {
		LOG_ERR("Cannot create %s (%d)", ctx->if_name_host, ctx->dev_fd);
	} else {
		/* Create a thread that will handle incoming data from host */
		create_rx_handler(ctx);
	}

	/* The simulated radio link is always present, so bring the carrier up
	 * and mark the interface dormant. It leaves dormant (becomes fully up)
	 * only once the supplicant authorizes the controlled port on a
	 * successful connection (see wifi_drv_set_supp_port()).
	 */
	net_eth_carrier_on(iface);
	net_if_dormant_on(iface);
}

int wifi_if_start(const struct device *dev, struct net_if *iface)
{
	struct wifi_context *context = dev->data;

	ARG_UNUSED(iface);

	context->status = true;
	return 0;
}

int wifi_if_stop(const struct device *dev, struct net_if *iface)
{
	struct wifi_context *context = dev->data;

	ARG_UNUSED(iface);

	context->status = false;
	return 0;
}

int wifi_if_set_config(const struct device *dev,
		       struct net_if *iface,
		       enum ethernet_config_type type,
		       const struct ethernet_config *config)
{
	int ret = 0;

	ARG_UNUSED(iface);

	if (IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE) &&
	    type == ETHERNET_CONFIG_TYPE_PROMISC_MODE) {
		struct wifi_context *context = dev->data;

		if (config->promisc_mode) {
			if (context->promisc_mode) {
				return -EALREADY;
			}

			context->promisc_mode = true;
		} else {
			if (!context->promisc_mode) {
				return -EALREADY;
			}

			context->promisc_mode = false;
		}

		ret = wifi_promisc_mode(context->if_name_host,
				       context->promisc_mode);
	} else if (type == ETHERNET_CONFIG_TYPE_MAC_ADDRESS) {
		struct wifi_context *context = dev->data;

		memcpy(context->mac_addr, config->mac_address.addr,
		       sizeof(context->mac_addr));

		if (context->supplicant_drv_ctx != NULL &&
		    context->supplicant_callbacks.mac_changed != NULL) {
			context->supplicant_callbacks.mac_changed(context->supplicant_drv_ctx);
		}
	} else {
		/* Nothing to do */
	}

	return ret;
}

#ifdef CONFIG_NET_STATISTICS_ETHERNET
struct net_stats_eth *wifi_if_stats_get(const struct device *dev, struct net_if *iface)
{
	struct wifi_context *context = dev->data;

	ARG_UNUSED(iface);

	return &(context->stats_eth);
}
#endif

enum ethernet_hw_caps wifi_if_caps_get(const struct device *dev, struct net_if *iface)
{
	enum ethernet_hw_caps caps = (ETHERNET_LINK_10BASE |
			ETHERNET_LINK_100BASE | ETHERNET_LINK_1000BASE);

	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return caps;
}

int wifi_if_send(const struct device *dev, struct net_pkt *pkt)
{
	struct wifi_context *ctx = dev->data;
	int count = net_pkt_get_len(pkt);
	int ret;

	if (ctx->name[0] == '\0') {
		ret = net_if_get_name(ctx->iface, ctx->name, sizeof(ctx->name) - 1);
		if (ret < 0) {
			LOG_DBG("Cannot get interface name for %d", ctx->if_index);
		}
	}

	ret = net_pkt_read(pkt, ctx->send, count);
	if (ret) {
		return ret;
	}

	LOG_DBG("Send pkt %p len %d", pkt, count);

	if (extra_debug) {
		LOG_HEXDUMP_DBG(ctx->send, count, "pkt");
	}

	ret = wifi_write_data(ctx->dev_fd, ctx->send, count);
	if (ret < 0) {
		LOG_DBG("Cannot send pkt %p (%d)", pkt, ret);
	}

	return ret < 0 ? ret : 0;
}

static void add_native_sim_wifi_options(void)
{
	static struct args_struct_t wifi_options[] = {
		{
			.is_mandatory = false,
			.option = "wifi-if",
			.name = "name",
			.type = 's',
			.dest = (void *)&if_name_cmd_opt,
			.descript = "Name of the host Wi-Fi interface to use",
		},
		{
			.is_mandatory = false,
			.option = "wifi-mac-addr",
			.name = "mac",
			.type = 's',
			.dest = (void *)&mac_addr_cmd_opt,
			.descript = "MAC address for the Wi-Fi interface",
		},
		ARG_TABLE_ENDMARKER,
	};

	native_add_command_line_opts(wifi_options);
}

NATIVE_TASK(add_native_sim_wifi_options, PRE_BOOT_1, 10);
