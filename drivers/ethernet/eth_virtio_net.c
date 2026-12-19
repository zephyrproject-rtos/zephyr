/*
 * Copyright (c) 2025 Antmicro <www.antmicro.com>
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>
#include "eth.h"

#define DT_DRV_COMPAT virtio_net
LOG_MODULE_REGISTER(virtio_net, CONFIG_ETHERNET_LOG_LEVEL);

enum _virtio_feature_bits {
	VIRTIO_NET_F_CSUM,
	VIRTIO_NET_F_GUEST_CSUM,
	VIRTIO_NET_F_CTRL_GUEST_OFFLOADS,
	VIRTIO_NET_F_MTU,
	VIRTIO_NET_F_MAC = 5,
	VIRTIO_NET_F_GUEST_TSO4 = 7,
	VIRTIO_NET_F_GUEST_TSO6,
	VIRTIO_NET_F_GUEST_ECN,
	VIRTIO_NET_F_GUEST_UFO,
	VIRTIO_NET_F_HOST_TSO4,
	VIRTIO_NET_F_HOST_TSO6,
	VIRTIO_NET_F_HOST_ECN,
	VIRTIO_NET_F_HOST_UFO,
	VIRTIO_NET_F_MRG_RXBUF,
	VIRTIO_NET_F_STATUS,
	VIRTIO_NET_F_CTRL_VQ,
	VIRTIO_NET_F_CTRL_RX,
	VIRTIO_NET_F_CTRL_VLAN,
	VIRTIO_NET_F_CTRL_RX_EXTRA,
	VIRTIO_NET_F_GUEST_ANNOUNCE,
	VIRTIO_NET_F_MQ,
	VIRTIO_NET_F_CTRL_MAC_ADDR,
	VIRTIO_NET_F_HASH_TUNNEL = 51,
	VIRTIO_NET_F_VQ_NOTF_COAL,
	VIRTIO_NET_F_NOTF_COAL,
	VIRTIO_NET_F_GUEST_USO4,
	VIRTIO_NET_F_GUEST_USO6,
	VIRTIO_NET_F_HOST_USO,
	VIRTIO_NET_F_HASH_REPORT,
	VIRTIO_NET_F_GUEST_HDRLEN = 59,
	VIRTIO_NET_F_RSS,
	VIRTIO_NET_F_RSC_EXT,
	VIRTIO_NET_F_STANDBY,
	VIRTIO_NET_F_SPEED_DUPLEX
};

struct _virtio_net_config {
	uint8_t mac[6];
	/* More fields exist if certain features are set by the device */
};

/* Header prepending every sent and received Ethernet frame */
struct _virtio_net_hdr {
	uint8_t flags;
	uint8_t gso_type;
	uint16_t hdr_len;
	uint16_t gso_size;
	uint16_t csum_start;
	uint16_t csum_offset;
	uint16_t num_buffers;
	/* There are three more fields if device has VIRTIO_NET_F_HASH_REPORT set */
};

enum _virtio_net_hdr_flags {
	VIRTIO_NET_HDR_F_NEEDS_CSUM = 1,
	VIRTIO_NET_HDR_F_DATA_VALID = 2,
	VIRTIO_NET_HDR_F_RSC_INFO = 4
};

enum _virtio_net_hdr_gso_types {
	VIRTIO_NET_HDR_GSO_NONE,
	VIRTIO_NET_HDR_GSO_TCPV4,
	VIRTIO_NET_HDR_GSO_UDP = 3,
	VIRTIO_NET_HDR_GSO_TCPV6,
	VIRTIO_NET_HDR_GSO_UDP_L4,
	VIRTIO_NET_HDR_GSO_ECN = 0x80
};

#define VIRTIO_NET_BUFLEN                                                                          \
	(NET_ETH_MAX_FRAME_SIZE + sizeof(struct _virtio_net_hdr))

#if defined(CONFIG_ETH_VIRTIO_NET_USO) || defined(CONFIG_ETH_VIRTIO_NET_TSO)
#define VIRTIO_NET_GSO 1
#endif

#if defined(VIRTIO_NET_GSO)
/* Room for a block and its link layer header */
#define VIRTIO_NET_TX_FRAME_LEN                                                                    \
	MAX(NET_ETH_MAX_FRAME_SIZE,                                                                \
	    CONFIG_ETH_VIRTIO_NET_GSO_MAX_SIZE + sizeof(struct net_eth_vlan_hdr))
#else
#define VIRTIO_NET_TX_FRAME_LEN NET_ETH_MAX_FRAME_SIZE
#endif

#define VIRTIO_NET_TX_BUFLEN (VIRTIO_NET_TX_FRAME_LEN + sizeof(struct _virtio_net_hdr))

/* Largest number of UDP segments that a Linux host takes in one block */
#define VIRTIO_NET_GSO_MAX_SEGMENTS 128

/* virtqueue pairs are numbered from 1 upwards */
/* convert pair number to virtqueue index */
#define VIRTQ_RX(n) ((n - 1) * 2)
#define VIRTQ_TX(n) (VIRTQ_RX(n) + 1)

struct virtnet_config {
	const struct device *vdev;
	struct net_eth_mac_config mcfg;
	unsigned int inst;
};

/* Allows virtnet_rx_cb to know which virtqueue it was called by */
struct _rx_cb_data {
	struct virtnet_data *data;
	uint16_t buf_no;
};

/*
 * Maximum descriptors per direct TX submission: 1 for the Virtio header plus
 * up to 16 payload fragments. A standard 1518-byte Ethernet frame takes 12
 * default 128-byte net_buf fragments, so 16 fragments cover full frames even
 * with separate L2/L3/L4 header fragments while bounding the stack-allocated
 * submission array; packets with more fragments fall back to the copy path.
 */
#define VIRTIO_NET_TX_DESCRIPTORS 17U
#define VIRTIO_NET_TX_QUEUE_SIZE                                                                   \
	BIT(LOG2CEIL((uint32_t)CONFIG_ETH_VIRTIO_NET_TX_BUFFERS * VIRTIO_NET_TX_DESCRIPTORS))

struct virtnet_tx {
	void *fifo_link;
	struct k_fifo *pool;
	struct net_pkt *pkt;
	uint8_t buf[VIRTIO_NET_TX_BUFLEN] __aligned(__alignof__(struct _virtio_net_hdr));
};

struct virtnet_data {
	const struct device *dev;
	struct virtq vqs[2];
	struct net_if *iface;
	const struct _virtio_net_config *virtio_devcfg;
	uint8_t mac[6];
	struct _rx_cb_data rx_cb_data[CONFIG_ETH_VIRTIO_NET_RX_BUFFERS];
#if defined(VIRTIO_NET_GSO)
	uint8_t gso_types; /* BIT(enum net_gso_type) for the blocks the device splits */
#endif
	struct k_fifo tx_free;
	struct virtnet_tx tx[CONFIG_ETH_VIRTIO_NET_TX_BUFFERS];
	uint8_t rxb[CONFIG_ETH_VIRTIO_NET_RX_BUFFERS][VIRTIO_NET_BUFLEN];
};

static enum ethernet_hw_caps virtnet_get_capabilities(const struct device *dev __unused,
						     struct net_if *iface __unused)
{
	return ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE | ETHERNET_LINK_1000BASE |
	       ETHERNET_LINK_2500BASE | ETHERNET_LINK_5000BASE;
}

static void virtnet_tx_done(void *priv, uint32_t len)
{
	struct virtnet_tx *tx = priv;

	ARG_UNUSED(len);

	net_pkt_unref(tx->pkt);
	k_fifo_put(tx->pool, tx);
}

#if defined(VIRTIO_NET_GSO)
static const struct {
	int feature;
	enum net_gso_type type;
} virtnet_gso_features[] = {
#if defined(CONFIG_ETH_VIRTIO_NET_USO)
	{VIRTIO_NET_F_HOST_USO, NET_GSO_UDP_L4},
#endif
#if defined(CONFIG_ETH_VIRTIO_NET_TSO)
	{VIRTIO_NET_F_HOST_TSO4, NET_GSO_TCPV4},
	{VIRTIO_NET_F_HOST_TSO6, NET_GSO_TCPV6},
#endif
};

static void virtnet_negotiate_gso(const struct device *vdev, struct virtnet_data *data)
{
	bool offered = false;

	ARRAY_FOR_EACH(virtnet_gso_features, i) {
		if (virtio_read_device_feature_bit(vdev, virtnet_gso_features[i].feature)) {
			offered = true;
		}
	}

	/* The segmentation features may only be accepted together with CSUM */
	if (!offered || !virtio_read_device_feature_bit(vdev, VIRTIO_NET_F_CSUM) ||
	    virtio_write_driver_feature_bit(vdev, VIRTIO_NET_F_CSUM, true) != 0) {
		return;
	}

	ARRAY_FOR_EACH(virtnet_gso_features, i) {
		int feature = virtnet_gso_features[i].feature;

		if (virtio_read_device_feature_bit(vdev, feature) &&
		    virtio_write_driver_feature_bit(vdev, feature, true) == 0) {
			data->gso_types |= BIT(virtnet_gso_features[i].type);
		}
	}
}

static uint32_t virtnet_sum_be16(uint32_t sum, const uint8_t *bytes, size_t len)
{
	for (size_t i = 0U; i < len; i += sizeof(uint16_t)) {
		sum += sys_get_be16(&bytes[i]);
	}

	return sum;
}

/* Describe the block in the frame to the device. The device needs the sum of
 * the pseudo header in the checksum field, and completes it for every segment.
 */
static int virtnet_fill_gso_hdr(struct net_pkt *pkt, struct _virtio_net_hdr *hdr, uint8_t *frame,
				size_t len)
{
	enum net_gso_type type = net_pkt_gso_type(pkt);
	size_t l3 = sizeof(struct net_eth_hdr);
	uint16_t ptype = sys_get_be16(&frame[l3 - sizeof(uint16_t)]);
	const uint8_t *addrs;
	size_t addrs_len;
	size_t l4_hdr_len;
	size_t csum_offset;
	uint8_t gso_type;
	uint8_t proto;
	uint32_t sum;
	size_t l4;

	if (ptype == NET_ETH_PTYPE_VLAN) {
		l3 = sizeof(struct net_eth_vlan_hdr);
	}

	l4 = l3 + net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt);

	if (type == NET_GSO_UDP_L4) {
		proto = NET_IPPROTO_UDP;
		gso_type = VIRTIO_NET_HDR_GSO_UDP_L4;
		l4_hdr_len = sizeof(struct net_udp_hdr);
		csum_offset = offsetof(struct net_udp_hdr, chksum);
	} else {
		proto = NET_IPPROTO_TCP;
		gso_type = (type == NET_GSO_TCPV6) ? VIRTIO_NET_HDR_GSO_TCPV6
						   : VIRTIO_NET_HDR_GSO_TCPV4;
		csum_offset = offsetof(struct net_tcp_hdr, chksum);

		if (l4 + sizeof(struct net_tcp_hdr) >= len) {
			return -EINVAL;
		}

		/* The header length includes the TCP options */
		l4_hdr_len = (frame[l4 + offsetof(struct net_tcp_hdr, offset)] >> 4) * 4U;
		if (l4_hdr_len < sizeof(struct net_tcp_hdr)) {
			return -EINVAL;
		}
	}

	if (l4 + l4_hdr_len >= len) {
		return -EINVAL;
	}

	if (net_pkt_family(pkt) == NET_AF_INET6) {
		addrs = &frame[l3 + offsetof(struct net_ipv6_hdr, src)];
		addrs_len = 2U * sizeof(struct net_in6_addr);
	} else {
		addrs = &frame[l3 + offsetof(struct net_ipv4_hdr, src)];
		addrs_len = 2U * sizeof(struct net_in_addr);
	}

	sum = virtnet_sum_be16(proto + (len - l4), addrs, addrs_len);
	while ((sum >> 16) != 0U) {
		sum = (sum & 0xffffU) + (sum >> 16);
	}

	sys_put_be16(sum, &frame[l4 + csum_offset]);

	hdr->flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
	hdr->gso_type = gso_type;
	hdr->hdr_len = sys_cpu_to_le16(l4 + l4_hdr_len);
	hdr->gso_size = sys_cpu_to_le16(net_pkt_gso_size(pkt));
	hdr->csum_start = sys_cpu_to_le16(l4);
	hdr->csum_offset = sys_cpu_to_le16(csum_offset);

	return 0;
}
#endif /* VIRTIO_NET_GSO */

static int virtnet_send(const struct device *dev, struct net_pkt *pkt)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct virtnet_config *config = dev->config;
	struct virtnet_data *data = dev->data;
	struct virtq *vq = &data->vqs[VIRTQ_TX(1)];
	struct virtq_buf bufs[VIRTIO_NET_TX_DESCRIPTORS];
	bool is_block = net_pkt_gso_type(pkt) != NET_GSO_NONE;
	size_t len = net_pkt_get_len(pkt);
	uint16_t count = 1U;
	int ret;

	if (len > (is_block ? VIRTIO_NET_TX_FRAME_LEN : NET_ETH_MAX_FRAME_SIZE)) {
		return -EMSGSIZE;
	}

	struct virtnet_tx *tx = k_fifo_get(&data->tx_free, k_is_in_isr() ? K_NO_WAIT : K_FOREVER);

	if (tx == NULL) {
		return -EBUSY;
	}

	struct _virtio_net_hdr *hdr = (struct _virtio_net_hdr *)tx->buf;
	uint8_t *frame = tx->buf + sizeof(*hdr);
	bool copy_frame = is_block;

	(void)memset(hdr, 0, sizeof(*hdr));
	bufs[0] = (struct virtq_buf){.addr = tx->buf, .len = sizeof(*hdr)};

	if (!copy_frame) {
		for (struct net_buf *frag = pkt->frags; frag != NULL; frag = frag->frags) {
			if (frag->len == 0U) {
				continue;
			}
			if (count == ARRAY_SIZE(bufs) || count >= vq->num) {
				/* Keep 1-descriptor queues and deeply fragmented frames usable. */
				copy_frame = true;
				break;
			}
			bufs[count] = (struct virtq_buf){.addr = frag->data, .len = frag->len};
			count++;
		}
	}

	if (copy_frame) {
		if (net_buf_linearize(frame, VIRTIO_NET_TX_FRAME_LEN, pkt->frags, 0, len) != len) {
			k_fifo_put(&data->tx_free, tx);
			return -EIO;
		}
#if defined(VIRTIO_NET_GSO)
		if (is_block) {
			ret = virtnet_fill_gso_hdr(pkt, hdr, frame, len);
			if (ret < 0) {
				k_fifo_put(&data->tx_free, tx);
				return ret;
			}
		}
#endif
		bufs[0].len += (uint32_t)len;
		count = 1U;
	}

	/* Ethernet L2 releases its reference after send returns. */
	tx->pkt = net_pkt_ref(pkt);
	if (tx->pkt == NULL) {
		k_fifo_put(&data->tx_free, tx);
		return -EINVAL;
	}
	ret = virtq_add_buffer_chain(vq, bufs, count, count, virtnet_tx_done, tx, K_FOREVER);
	if (ret != 0) {
		virtnet_tx_done(tx, 0);
		return ret;
	}
	virtio_notify_virtqueue(config->vdev, VIRTQ_TX(1));
	return 0;
}

void virtnet_rx_cb(void *priv, uint32_t len)
{
	const struct _rx_cb_data *p = priv;
	struct virtnet_data *data = p->data;
	uint16_t buf_no = p->buf_no;
	const struct virtnet_config *config = data->dev->config;
	struct virtq *vq = &data->vqs[VIRTQ_RX(1)];

	/*
	 * used_len is controlled by the device. Reject lengths that would
	 * underflow the header subtraction or read past rxb, but still requeue
	 * the buffer below so the RX queue keeps working.
	 */
	if (len <= sizeof(struct _virtio_net_hdr) || len > VIRTIO_NET_BUFLEN) {
		LOG_ERR("invalid RX used_len %u", len);
	} else {
		len -= sizeof(struct _virtio_net_hdr);
		struct net_pkt *pkt =
			net_pkt_rx_alloc_with_buffer(data->iface, len, NET_AF_UNSPEC, 0, K_FOREVER);

		if (pkt == NULL) {
			LOG_ERR("received packet, but could not pass it to the operating system");
		} else if (net_pkt_write(pkt, &(data->rxb[buf_no][sizeof(struct _virtio_net_hdr)]),
					 len)) {
			LOG_ERR("could not copy entire received packet");
			net_pkt_unref(pkt);
		} else if (net_recv_data(data->iface, pkt)) {
			LOG_ERR("operating system failed to receive packet");
			net_pkt_unref(pkt);
		} else {
			/* Packet received correctly, no error */
		}
	}

	struct virtq_buf vqbuf[] = {{.addr = &(data->rxb[buf_no]), .len = VIRTIO_NET_BUFLEN}};

	virtq_add_buffer_chain(vq, vqbuf, 1, 0, virtnet_rx_cb, priv, K_FOREVER);
	virtio_notify_virtqueue(config->vdev, VIRTQ_RX(1));
}

static void virtnet_if_init(struct net_if *iface)
{
	ethernet_init(iface);
	const struct device *dev = net_if_get_device(iface);

	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtnet_data *data = dev->data;
	const struct virtnet_config *config = dev->config;

	data->iface = iface;
	net_if_set_link_addr(iface, data->mac, sizeof(data->virtio_devcfg->mac), NET_LINK_ETHERNET);

#if defined(VIRTIO_NET_GSO)
	if (data->gso_types != 0U) {
		net_if_set_gso_limits(iface, data->gso_types, CONFIG_ETH_VIRTIO_NET_GSO_MAX_SIZE,
				      VIRTIO_NET_GSO_MAX_SEGMENTS);
	}
#endif

	struct virtq *vq = &data->vqs[VIRTQ_RX(1)];

	for (int i = 0; i < CONFIG_ETH_VIRTIO_NET_RX_BUFFERS; i++) {
		data->rx_cb_data[i].data = data;
		data->rx_cb_data[i].buf_no = i;

		struct virtq_buf vqbuf[] = {{.addr = &(data->rxb[i]), .len = VIRTIO_NET_BUFLEN}};

		virtq_add_buffer_chain(vq, vqbuf, 1, 0, virtnet_rx_cb, &(data->rx_cb_data[i]),
				       K_FOREVER);
		virtio_notify_virtqueue(config->vdev, VIRTQ_RX(1));
	}
	LOG_DBG("initialization finished");
}

static int virtnet_dev_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct virtnet_config *config = dev->config;
	struct virtnet_data *data = dev->data;
	int ret;

	(void)net_eth_mac_load(&config->mcfg, data->mac);

	data->virtio_devcfg = virtio_get_device_specific_config(config->vdev, NULL);
	if (data->virtio_devcfg == NULL) {
		LOG_ERR("could not get config struct");
		return -ENODEV;
	}

#if defined(VIRTIO_NET_GSO)
	virtnet_negotiate_gso(config->vdev, data);
#endif

	ret = virtio_commit_feature_bits(config->vdev);
	if (ret != 0) {
		LOG_ERR("could not commit feature bits");
		return ret;
	}
	LOG_DBG("MAC address is %02x:%02x:%02x:%02x:%02x:%02x", data->mac[0], data->mac[1],
		data->mac[2], data->mac[3], data->mac[4], data->mac[5]);

	k_fifo_init(&data->tx_free);
	for (size_t i = 0; i < ARRAY_SIZE(data->tx); i++) {
		data->tx[i].pool = &data->tx_free;
		k_fifo_put(&data->tx_free, &data->tx[i]);
	}

	ret = virtio_init_virtqueues(config->vdev, data->vqs, 2);
	if (ret != 0) {
		LOG_ERR("could not initialize virtqueues");
		return ret;
	}
	/* every receive buffer and the transmit buffer take a descriptor */
	if ((data->vqs[VIRTQ_RX(1)].num < CONFIG_ETH_VIRTIO_NET_RX_BUFFERS) ||
	    (data->vqs[VIRTQ_TX(1)].num < 1U)) {
		LOG_ERR("virtqueues are too small");
		return -ENOTSUP;
	}
	virtio_finalize_init(config->vdev);

	return 0;
}

static DEVICE_API(ethernet, virtnet_api) = {
	.iface_api.init = virtnet_if_init,
	.get_capabilities = virtnet_get_capabilities,
	.send = virtnet_send,
};

#define VIRTIO_NET_DEFINE(inst)                                                                    \
	VIRTQ_STORAGE_DEFINE(virtnet_rxq_##inst, CONFIG_ETH_VIRTIO_NET_RX_BUFFERS);                \
	VIRTQ_STORAGE_DEFINE(virtnet_txq_##inst, VIRTIO_NET_TX_QUEUE_SIZE);                        \
	static struct virtnet_data virtnet_data_##inst = {                                         \
		.dev = DEVICE_DT_INST_GET(inst),                                                   \
		.vqs = {                                                                           \
			[VIRTQ_RX(1)] = VIRTQ_INITIALIZER(virtnet_rxq_##inst,                      \
							  CONFIG_ETH_VIRTIO_NET_RX_BUFFERS),       \
			[VIRTQ_TX(1)] = VIRTQ_INITIALIZER(virtnet_txq_##inst,                      \
							  VIRTIO_NET_TX_QUEUE_SIZE),               \
		},                                                                                 \
	};                                                                                         \
	static const struct virtnet_config virtnet_config_##inst = {                               \
		.vdev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                       \
		.mcfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(inst),                                     \
	};                                                                                         \
	ETH_NET_DEVICE_DT_INST_DEFINE(inst, virtnet_dev_init, NULL, &virtnet_data_##inst,          \
				      &virtnet_config_##inst, CONFIG_ETH_INIT_PRIORITY,            \
				      &virtnet_api, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(VIRTIO_NET_DEFINE);
