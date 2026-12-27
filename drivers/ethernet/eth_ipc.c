/*
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Point-to-point Ethernet between two cores over the IPC service: each frame
 * is one message on one IPC service endpoint. The backend (e.g. ICMsg over shared
 * memory and MBOX) does the handshake, the cache maintenance and the restart
 * detection; the carrier follows the endpoint binding.
 */

#define DT_DRV_COMPAT zephyr_ipc_ethernet

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/ipc/ipc_service.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(eth_ipc, CONFIG_ETHERNET_LOG_LEVEL);

/* ICMsg reads each message into a CONFIG_PBUF_RX_READ_BUF_SIZE buffer on this stack */
#if defined(CONFIG_IPC_SERVICE_BACKEND_ICMSG_WQ_ENABLE)
#define ETH_IPC_ICMSG_RX_STACK_SIZE CONFIG_IPC_SERVICE_BACKEND_ICMSG_WQ_STACK_SIZE
#else
#define ETH_IPC_ICMSG_RX_STACK_SIZE CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE
#endif

/* TX buffer full: retry briefly so a burst from the faster core is not dropped */
#define ETH_IPC_SEND_RETRIES  10
#define ETH_IPC_SEND_RETRY_US 100

struct eth_ipc_config {
	struct net_eth_mac_config mac_cfg;
	const struct device *ipc;
};

struct eth_ipc_data {
	const struct device *dev;
	struct net_if *iface;
	uint8_t mac[NET_ETH_ADDR_LEN];
	struct ipc_ept ept;
	struct ipc_ept_cfg ept_cfg;
	struct k_work bind_work;
	uint8_t tx_buf[NET_ETH_MAX_FRAME_SIZE];
};

static void eth_ipc_bind(struct k_work *work)
{
	struct eth_ipc_data *data = CONTAINER_OF(work, struct eth_ipc_data, bind_work);
	const struct device *dev = data->dev;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eth_ipc_config *cfg = dev->config;
	int ret = ipc_service_register_endpoint(cfg->ipc, &data->ept, &data->ept_cfg);

	if (ret < 0) {
		LOG_ERR("endpoint registration failed: %d", ret);
	}
}

/* bound/unbound may run in an ISR (e.g. ICBMsg calls them from its MBOX callback):
 * net_eth_carrier_on/off() only flag the change, the Ethernet L2 applies it from a work item
 */
static void eth_ipc_bound(void *priv)
{
	struct eth_ipc_data *data = priv;

	LOG_DBG("link up");
	net_eth_carrier_on(data->iface);
}

static void eth_ipc_unbound(void *priv)
{
	struct eth_ipc_data *data = priv;

	LOG_DBG("link down");
	net_eth_carrier_off(data->iface);
	/* register again to bind when the peer is back, outside the backend's callback */
	k_work_submit(&data->bind_work);
}

/* may run in an ISR (e.g. ICBMsg calls it from its MBOX callback): no waiting */
static void eth_ipc_received(const void *buf, size_t len, void *priv)
{
	struct eth_ipc_data *data = priv;
	struct net_pkt *pkt;

	if (len > NET_ETH_MAX_FRAME_SIZE) {
		LOG_DBG("rx frame too long: %zu", len);
		return;
	}

	pkt = net_pkt_rx_alloc_with_buffer(data->iface, len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (pkt == NULL) {
		LOG_DBG("rx frame dropped");
		return;
	}

	if (net_pkt_write(pkt, buf, len) != 0) {
		net_pkt_unref(pkt);
		return;
	}

	if (net_recv_data(data->iface, pkt) < 0) {
		net_pkt_unref(pkt);
	}
}

static int eth_ipc_send(const struct device *dev, struct net_pkt *pkt)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct eth_ipc_data *data = dev->data;
	size_t len = net_pkt_get_len(pkt);
	int ret;

	if (len > sizeof(data->tx_buf)) {
		return -EMSGSIZE;
	}

	ret = net_pkt_read(pkt, data->tx_buf, len);
	if (ret == 0) {
		for (int i = 0; i <= ETH_IPC_SEND_RETRIES; i++) {
			ret = ipc_service_send(&data->ept, data->tx_buf, len);
			if (ret != -ENOMEM) {
				break;
			}
			k_sleep(K_USEC(ETH_IPC_SEND_RETRY_US));
		}
	}

	return (ret < 0) ? ret : 0;
}

static void eth_ipc_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);

	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eth_ipc_config *cfg = dev->config;
	struct eth_ipc_data *data = dev->data;
	int ret;

	data->iface = iface;
	net_if_set_link_addr(iface, data->mac, sizeof(data->mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
	net_if_carrier_off(iface); /* until the endpoint is bound */

	ret = ipc_service_open_instance(cfg->ipc);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("IPC instance open failed: %d", ret);
		return;
	}

	k_work_submit(&data->bind_work);
}

static enum ethernet_hw_caps eth_ipc_get_capabilities(const struct device *dev,
						       struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	/* point-to-point: every frame is delivered, i.e. always promiscuous */
	return ETHERNET_LINK_100BASE | ETHERNET_PROMISC_MODE;
}

static int eth_ipc_set_config(const struct device *dev, struct net_if *iface,
			      enum ethernet_config_type type,
			      const struct ethernet_config *config)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	ARG_UNUSED(config);

	switch (type) {
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS: /* the L2 sets the link address */
		return 0;
	default:
		return -ENOTSUP;
	}
}

static DEVICE_API(ethernet, eth_ipc_api) = {
	.iface_api.init = eth_ipc_iface_init,
	.get_capabilities = eth_ipc_get_capabilities,
	.set_config = eth_ipc_set_config,
	.send = eth_ipc_send,
};

static int eth_ipc_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct eth_ipc_config *cfg = dev->config;
	struct eth_ipc_data *data = dev->data;
	int ret;

	data->dev = dev;
	k_work_init(&data->bind_work, eth_ipc_bind);

	ret = net_eth_mac_load(&cfg->mac_cfg, data->mac);
	if (ret == -ENODATA) {
		/* set it with ETHERNET_CONFIG_TYPE_MAC_ADDRESS, admin up fails until then */
		LOG_DBG("No MAC address configured for %s", dev->name);
		ret = 0;
	}

	return ret;
}

#define ETH_IPC_DEFINE(n)                                                                          \
	IF_ENABLED(DT_NODE_HAS_COMPAT(DT_INST_PARENT(n), zephyr_ipc_icmsg),                        \
		   (BUILD_ASSERT(CONFIG_PBUF_RX_READ_BUF_SIZE >= NET_ETH_MAX_FRAME_SIZE,           \
				 "ICMsg stalls on frames larger than "                             \
				 "CONFIG_PBUF_RX_READ_BUF_SIZE, raise it and "                     \
				 "CONFIG_IPC_SERVICE_BACKEND_ICMSG_WQ_STACK_SIZE");                \
		    BUILD_ASSERT(ETH_IPC_ICMSG_RX_STACK_SIZE > CONFIG_PBUF_RX_READ_BUF_SIZE,       \
				 "the ICMsg RX stack (its work queue, or the system work queue "   \
				 "without CONFIG_IPC_SERVICE_BACKEND_ICMSG_WQ_ENABLE) must "       \
				 "hold the CONFIG_PBUF_RX_READ_BUF_SIZE buffer");))                \
	static struct eth_ipc_data eth_ipc_data_##n = {                                            \
		.ept_cfg = {                                                                       \
			.name = DT_INST_PROP(n, endpoint_name),                                    \
			.cb = {                                                                    \
				.bound = eth_ipc_bound,                                            \
				.unbound = eth_ipc_unbound,                                        \
				.received = eth_ipc_received,                                      \
			},                                                                         \
			.priv = &eth_ipc_data_##n,                                                 \
		},                                                                                 \
	};                                                                                         \
	static const struct eth_ipc_config eth_ipc_config_##n = {                                  \
		.mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(n),                                     \
		.ipc = DEVICE_DT_GET(DT_INST_PARENT(n)),                                           \
	};                                                                                         \
	ETH_NET_DEVICE_DT_INST_DEFINE(n, eth_ipc_init, NULL, &eth_ipc_data_##n,                    \
				      &eth_ipc_config_##n, CONFIG_ETH_INIT_PRIORITY,               \
				      &eth_ipc_api, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(ETH_IPC_DEFINE)
